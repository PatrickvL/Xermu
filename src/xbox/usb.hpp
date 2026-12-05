#pragma once
// MCPX USB: two OHCI host controllers (4 root ports each), the devices
// behind them, and the Xbox controller (an internal 3-port hub with the XID
// gamepad on its port 1).
//
// XAPI's USB stack (OHCI, hub and XID drivers) is linked into every title,
// so the device side is what has to be right: the controller walks the
// schedule the driver builds in guest RAM (HCCA, endpoint and transfer
// descriptors) once a 1 ms frame, and the devices answer the standard,
// hub-class and XID requests with the descriptors and reports the hardware
// has.  References: the OHCI 1.0a specification, USB 1.1 chapters 9 and 11,
// and xemu's XID gamepad (hw/xbox/xid*.c) for the XID requests and reports.
#include <cstdint>
#include <cstring>
#include <memory>

namespace xbox {

// ========================= Gamepad input hook ==============================
// One per controller port, set by the frontend (no mapping here); the
// device reads it whenever the title polls.  Default: a pad in port 0 with
// nothing pressed (headless runs); ports 1-3 empty.

struct XboxPadInput {
    bool     connected = false;
    uint16_t buttons = 0;          // XID digital buttons (XPAD_*)
    uint8_t  analog[8] = {};       // A, B, X, Y, Black, White, left trigger, right trigger
    int16_t  thumb[4] = {};        // left X, left Y, right X, right Y
    // Written by the title (XID output report): rumble motor strengths.
    uint16_t rumble_left = 0, rumble_right = 0;
};

// XID digital button bits (wButtons).
static constexpr uint16_t XPAD_DPAD_UP    = 0x0001;
static constexpr uint16_t XPAD_DPAD_DOWN  = 0x0002;
static constexpr uint16_t XPAD_DPAD_LEFT  = 0x0004;
static constexpr uint16_t XPAD_DPAD_RIGHT = 0x0008;
static constexpr uint16_t XPAD_START      = 0x0010;
static constexpr uint16_t XPAD_BACK       = 0x0020;
static constexpr uint16_t XPAD_LEFT_THUMB = 0x0040;
static constexpr uint16_t XPAD_RIGHT_THUMB= 0x0080;

static constexpr int XBOX_PAD_PORTS = 4;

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

// ============================ XID gamepad ==================================
// The original Xbox controller's function (Microsoft 045E:0202): one
// interface of class 0x58 (XID) with interrupt endpoints 1 IN and 2 OUT.
// Input report (20 bytes): 00 14, wButtons, 8 analog buttons, 4 thumb axes;
// output report (6 bytes): 00 06, left and right rumble.

struct XidGamepad : UsbDevice {
    XboxPadInput* pad = nullptr;

    static constexpr uint8_t kDevice[18] = {
        18, usb::DT_DEVICE, 0x10, 0x01,   // USB 1.1
        0x00, 0x00, 0x00, 0x40,           // class per interface; EP0 64 bytes
        0x5E, 0x04, 0x02, 0x02,           // 045E:0202
        0x00, 0x01, 0, 0, 0, 1,           // bcdDevice 1.00, no strings, 1 configuration
    };
    static constexpr uint8_t kConfig[32] = {
        9, usb::DT_CONFIG, 32, 0, 1, 1, 0, 0x80, 50,           // 1 interface, bus powered, 100 mA
        9, 4, 0, 0, 2, 0x58, 0x42, 0x00, 0,                    // interface 0: XID
        7, 5, 0x81, 0x03, 0x20, 0x00, 4,                       // EP1 IN, interrupt, 32 bytes, 4 ms
        7, 5, 0x02, 0x03, 0x20, 0x00, 4,                       // EP2 OUT, interrupt, 32 bytes, 4 ms
    };
    // XID descriptor: XID 1.00, gamepad, 20-byte input / 6-byte output reports.
    static constexpr uint8_t kXid[16] = {
        16, usb::DT_XID, 0x00, 0x01, 0x01, 0x01, 20, 6,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };

    void input_report(uint8_t r[20]) const {
        XboxPadInput none;
        const XboxPadInput& p = pad ? *pad : none;
        r[0] = 0; r[1] = 20;
        r[2] = (uint8_t)p.buttons; r[3] = (uint8_t)(p.buttons >> 8);
        memcpy(r + 4, p.analog, 8);
        for (int i = 0; i < 4; ++i) { r[12 + 2 * i] = (uint8_t)p.thumb[i]; r[13 + 2 * i] = (uint8_t)(p.thumb[i] >> 8); }
    }
    void output_report(const uint8_t* r, int len) {
        if (!pad || len < 6) return;
        pad->rumble_left = (uint16_t)(r[2] | (r[3] << 8));
        pad->rumble_right = (uint16_t)(r[4] | (r[5] << 8));
    }

protected:
    int descriptor(uint8_t type, uint8_t, uint8_t* data, int max) override {
        if (type == usb::DT_DEVICE) return usb_put(data, max, kDevice, sizeof(kDevice));
        if (type == usb::DT_CONFIG) return usb_put(data, max, kConfig, sizeof(kConfig));
        return -1;
    }
    int control(const uint8_t s[8], uint8_t* data, int len) override {
        const uint8_t type = s[0] & usb::TYPE_MASK, req = s[1];
        const uint16_t value = s[2] | (s[3] << 8);
        if (type == usb::TYPE_VENDOR && (s[0] & usb::RECIP_MASK) == usb::RECIP_INTERFACE) {
            if (req == usb::GET_DESCRIPTOR && value == 0x4200)        // XID descriptor
                return usb_put(data, len, kXid, sizeof(kXid));
            if (req == 1 && value == 0x0100) {                        // capabilities: input
                uint8_t c[20];
                memset(c, 0xFF, sizeof(c));
                c[0] = 0; c[1] = 20;
                return usb_put(data, len, c, sizeof(c));
            }
            if (req == 1 && value == 0x0200) {                        // capabilities: output
                const uint8_t c[6] = {0, 6, 0xFF, 0xFF, 0xFF, 0xFF};
                return usb_put(data, len, c, sizeof(c));
            }
            return -1;
        }
        if (type == usb::TYPE_CLASS && (s[0] & usb::RECIP_MASK) == usb::RECIP_INTERFACE) {
            if (req == 0x01 && value == 0x0100) {                     // HID GET_REPORT (input)
                uint8_t r[20];
                input_report(r);
                return usb_put(data, len, r, sizeof(r));
            }
            if (req == 0x09 && value == 0x0200) {                     // HID SET_REPORT (output)
                output_report(data, len);
                return 0;
            }
            return -1;
        }
        return UsbDevice::control(s, data, len);
    }
    UsbStatus data_in(uint8_t ep, uint8_t* buf, int max, int& len) override {
        len = 0;
        if (ep != 1 || !configuration) return UsbStatus::stall;
        uint8_t r[20];
        input_report(r);
        len = max < 20 ? max : 20;
        memcpy(buf, r, len);
        return UsbStatus::ack;
    }
    UsbStatus data_out(uint8_t ep, const uint8_t* buf, int len) override {
        if (ep != 2 || !configuration) return UsbStatus::stall;
        output_report(buf, len);
        return UsbStatus::ack;
    }
};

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

// The Xbox controller as plugged into a port: its hub with the gamepad on
// hub port 1.
struct XboxController {
    UsbHub     hub;
    XidGamepad pad;
    explicit XboxController(XboxPadInput* in) { pad.pad = in; hub.attach(0, &pad); }
};

// ======================== OHCI host controller =============================

namespace ohci {
static constexpr uint32_t REVISION          = 0x00;
static constexpr uint32_t CONTROL           = 0x04;
static constexpr uint32_t COMMAND_STATUS    = 0x08;
static constexpr uint32_t INTERRUPT_STATUS  = 0x0C;
static constexpr uint32_t INTERRUPT_ENABLE  = 0x10;
static constexpr uint32_t INTERRUPT_DISABLE = 0x14;
static constexpr uint32_t HCCA              = 0x18;
static constexpr uint32_t PERIOD_CURRENT_ED = 0x1C;
static constexpr uint32_t CONTROL_HEAD_ED   = 0x20;
static constexpr uint32_t CONTROL_CURRENT_ED= 0x24;
static constexpr uint32_t BULK_HEAD_ED      = 0x28;
static constexpr uint32_t BULK_CURRENT_ED   = 0x2C;
static constexpr uint32_t DONE_HEAD         = 0x30;
static constexpr uint32_t FM_INTERVAL       = 0x34;
static constexpr uint32_t FM_REMAINING      = 0x38;
static constexpr uint32_t FM_NUMBER         = 0x3C;
static constexpr uint32_t PERIODIC_START    = 0x40;
static constexpr uint32_t LS_THRESHOLD      = 0x44;
static constexpr uint32_t RH_DESCRIPTOR_A   = 0x48;
static constexpr uint32_t RH_DESCRIPTOR_B   = 0x4C;
static constexpr uint32_t RH_STATUS         = 0x50;
static constexpr uint32_t RH_PORT_STATUS0   = 0x54;

// HcControl
static constexpr uint32_t CTRL_CBSR_MASK    = 0x03;       // control/bulk service ratio
static constexpr uint32_t CTRL_PLE          = 0x04;       // periodic list enable
static constexpr uint32_t CTRL_IE           = 0x08;       // isochronous enable
static constexpr uint32_t CTRL_CLE          = 0x10;       // control list enable
static constexpr uint32_t CTRL_BLE          = 0x20;       // bulk list enable
static constexpr uint32_t CTRL_HCFS_MASK    = 0xC0;       // host controller functional state
static constexpr uint32_t CTRL_HCFS_RESET   = 0x00;
static constexpr uint32_t CTRL_HCFS_RESUME  = 0x40;
static constexpr uint32_t CTRL_HCFS_OPER    = 0x80;
static constexpr uint32_t CTRL_HCFS_SUSPEND = 0xC0;

// HcCommandStatus
static constexpr uint32_t CMD_HCR = 0x01, CMD_CLF = 0x02, CMD_BLF = 0x04;

// Interrupt status/enable bits
static constexpr uint32_t INTR_SO    = 0x00000001; // scheduling overrun
static constexpr uint32_t INTR_WDH   = 0x00000002; // writeback done head
static constexpr uint32_t INTR_SF    = 0x00000004; // start of frame
static constexpr uint32_t INTR_RD    = 0x00000008; // resume detected
static constexpr uint32_t INTR_UE    = 0x00000010; // unrecoverable error
static constexpr uint32_t INTR_FNO   = 0x00000020; // frame number overflow
static constexpr uint32_t INTR_RHSC  = 0x00000040; // root hub status change
static constexpr uint32_t INTR_OC    = 0x40000000; // ownership change
static constexpr uint32_t INTR_MIE   = 0x80000000; // master interrupt enable

// Defaults
static constexpr uint32_t FM_INTERVAL_DEFAULT = 0x27782EDF;  // FSMPS=0x2778, FI=0x2EDF (11999 bit times)

// HcRhPortStatus: read bits ...
static constexpr uint32_t PS_CCS  = 0x00000001, PS_PES = 0x00000002, PS_PSS = 0x00000004, PS_POCI = 0x00000008,
                          PS_PRS  = 0x00000010, PS_PPS = 0x00000100, PS_LSDA = 0x00000200,
                          PS_CSC  = 0x00010000, PS_PESC = 0x00020000, PS_PSSC = 0x00040000,
                          PS_OCIC = 0x00080000, PS_PRSC = 0x00100000;
static constexpr uint32_t PS_CHANGE_MASK = 0x001F0000;

// Condition codes (TD dword 0, bits 31:28)
static constexpr uint32_t CC_NOERROR = 0, CC_STALL = 4, CC_DEVICENOTRESPONDING = 5,
                          CC_DATAOVERRUN = 8, CC_DATAUNDERRUN = 9;
} // namespace ohci

// Device ticks per 1 ms USB frame (DEVICE_TICKS_PER_SECOND / 1000): the
// default FrameInterval (11999, frames of 12000 bit times at 12 MHz).
static constexpr uint32_t OHCI_FRAME_TICKS = 716;
// The frame timer counts in units of 1/(179 * 1024) bit time: a device tick
// (12 MHz / 716 kHz = 3000/179 bit times) is OHCI_TICK_UNITS, one of its
// 1024 CPU steps (device_clock.hpp) OHCI_STEP_UNITS.
static constexpr uint64_t OHCI_BIT_UNITS  = 179 * 1024;
static constexpr uint64_t OHCI_STEP_UNITS = 3000;
static constexpr uint64_t OHCI_TICK_UNITS = OHCI_STEP_UNITS * 1024;

struct OhciState {
    static constexpr int kMaxPorts = 4;
    uint32_t regs[64] = {};
    uint32_t num_ports = 4;
    uint32_t frame_counter = 0;  // frames run
    // Frame timer (OHCI 1.0a 6.3.1, 7.3): the position in the current frame
    // (OHCI_BIT_UNITS a bit time), the FrameInterval and FrameRemainingToggle
    // loaded at its start (HcFmInterval changes take effect at the next
    // SOF), and whether its periodic lists have run (when FrameRemaining
    // reaches PeriodicStart).
    uint64_t frame_pos = 0;
    uint32_t frame_fi = 0x2EDF;
    uint32_t frame_frt = 0;
    bool     periodic_done = true;
    bool     fno_pending = false;    // FrameNumber's MSb changed on entering USBOPERATIONAL
    uint32_t done_head = 0;      // retired TDs not yet written back
    uint8_t  done_count = 7;     // Done Queue Interrupt Counter (6.4.5.1)
    // Steps into the next device tick (Executor::tick_counter): HcFmRemaining
    // reads are exact to the CPU step.  Null: to the tick.
    const uint32_t* sub_tick = nullptr;
    // Guest RAM (the schedule and the transfer buffers are physical).
    uint8_t*  ram = nullptr;
    uint32_t  ram_size = 0;
    // Root ports: the device on each, and its status.
    UsbDevice* port_dev[kMaxPorts] = {};
    uint32_t   port_status[kMaxPorts] = {};
    // Interrupt line (PCI INTA#).
    using IrqCallback = void(*)(void* user, bool level);
    IrqCallback irq_callback = nullptr;
    void*       irq_user = nullptr;

    void init(uint32_t ports = 4) {
        memset(regs, 0, sizeof(regs));
        num_ports = ports > kMaxPorts ? kMaxPorts : ports;
        frame_counter = 0;
        frame_pos = 0;
        frame_fi = ohci::FM_INTERVAL_DEFAULT & 0x3FFF;
        frame_frt = 0;
        periodic_done = true;
        fno_pending = false;
        done_head = 0;
        done_count = 7;
        bus_bits = 0;
        cb_left = 1;
        so_pending = false;
        regs[ohci::REVISION >> 2]        = 0x00000110;  // OHCI 1.1
        regs[ohci::FM_INTERVAL >> 2]     = ohci::FM_INTERVAL_DEFAULT;
        regs[ohci::LS_THRESHOLD >> 2]    = 0x0628;
        regs[ohci::RH_DESCRIPTOR_A >> 2] = num_ports & 0xFF;
        for (uint32_t i = 0; i < num_ports; ++i) refresh_port(i);
        update_irq();
    }

    // Plug `dev` into root port `port` (0-based), or unplug (null).
    void attach(uint32_t port, UsbDevice* dev) {
        if (port >= num_ports) return;
        port_dev[port] = dev;
        port_status[port] &= ~(ohci::PS_PES | ohci::PS_PSS | ohci::PS_LSDA);
        refresh_port(port);
        port_status[port] |= ohci::PS_CSC;
        regs[ohci::INTERRUPT_STATUS >> 2] |= ohci::INTR_RHSC;
        update_irq();
    }

    bool irq_pending() const {
        const uint32_t en = regs[ohci::INTERRUPT_ENABLE >> 2];
        return (en & ohci::INTR_MIE) && (regs[ohci::INTERRUPT_STATUS >> 2] & en & ~ohci::INTR_MIE);
    }
    void update_irq() { if (irq_callback) irq_callback(irq_user, irq_pending()); }

    bool operational() const {
        return (regs[ohci::CONTROL >> 2] & ohci::CTRL_HCFS_MASK) == ohci::CTRL_HCFS_OPER;
    }
    // HcControl entered USBOPERATIONAL (7.1.2, 6.4.5.1): FrameRemaining is
    // loaded with FrameInterval, FrameNumber increments, the Done Queue
    // Interrupt Counter is 111b.  No SOF at this load: the first comes at
    // the next frame boundary, and the lists run from that frame on.
    void enter_operational() {
        frame_pos = 0;
        frame_fi = regs[ohci::FM_INTERVAL >> 2] & 0x3FFF;
        frame_frt = regs[ohci::FM_INTERVAL >> 2] & 0x80000000u;
        periodic_done = true;
        uint32_t& fn = regs[ohci::FM_NUMBER >> 2];
        const uint32_t old_fn = fn;
        fn = (fn + 1) & 0xFFFF;
        if ((old_fn ^ fn) & 0x8000) fno_pending = true;
        done_count = 7;
        cb_left = uint8_t((regs[ohci::CONTROL >> 2] & ohci::CTRL_CBSR_MASK) + 1);   // control first (6.4.1.1.2)
    }

    // Bit times into the current frame at which the periodic lists take
    // priority: FrameRemaining (FI down to 0) reaching PeriodicStart.
    uint64_t periodic_start_units() const {
        const uint32_t ps = regs[ohci::PERIODIC_START >> 2] & 0x3FFF;
        return ps >= frame_fi ? 0 : uint64_t(frame_fi - ps) * OHCI_BIT_UNITS;
    }

    // Device tick (hw tick): the frame timer runs while operational and
    // stands still otherwise.  A frame lasts FrameInterval + 1 bit times
    // (OHCI_FRAME_TICKS at the default 11999).
    void tick() {
        if (!operational()) return;
        frame_pos += OHCI_TICK_UNITS;
        for (int guard = 0; guard < 64; ++guard) {
            if (!periodic_done && frame_pos >= periodic_start_units()) {
                periodic_done = true;
                run_periodic();
            }
            const uint64_t len = uint64_t(frame_fi + 1) * OHCI_BIT_UNITS;
            if (frame_pos < len) break;
            frame_pos -= len;
            frame();
        }
    }

    // HcFmRemaining: FrameRemainingToggle and FrameRemaining (counting down
    // from FrameInterval once a bit time), to the CPU step.  0 while not
    // operational.
    uint32_t fm_remaining() const {
        if (!operational()) return 0;
        const uint32_t sub = sub_tick ? (*sub_tick < 1024 ? *sub_tick : 1023) : 0;
        const uint64_t bits = (frame_pos + uint64_t(sub) * OHCI_STEP_UNITS) / OHCI_BIT_UNITS;
        const uint32_t fr = bits >= frame_fi ? 0 : frame_fi - (uint32_t)bits;
        return frame_frt | fr;
    }

    // ---- guest memory ----
    uint32_t rd32(uint32_t pa) const {
        uint32_t v = 0;
        if (ram && pa <= ram_size - 4) memcpy(&v, ram + pa, 4);
        return v;
    }
    void wr32(uint32_t pa, uint32_t v) { if (ram && pa <= ram_size - 4) memcpy(ram + pa, &v, 4); }
    void wr16(uint32_t pa, uint16_t v) { if (ram && pa <= ram_size - 2) memcpy(ram + pa, &v, 2); }
    // A TD buffer [cbp, be]: up to two pages (the second from be's page).
    uint32_t buf_pa(uint32_t cbp, uint32_t be, uint32_t off) const {
        const uint32_t first = 0x1000 - (cbp & 0xFFF);
        if ((cbp & ~0xFFFu) == (be & ~0xFFFu) || off < first) return cbp + off;
        return (be & ~0xFFFu) + (off - first);
    }
    // A byte of a TD buffer: like rd32 / wr32, one outside RAM reads 0 and
    // a write there is dropped (what the bus does there is not known).
    uint8_t buf_rd(uint32_t pa) const { return ram && pa < ram_size ? ram[pa] : 0; }
    void buf_wr(uint32_t pa, uint8_t v) { if (ram && pa < ram_size) ram[pa] = v; }
    static uint32_t buf_len(uint32_t cbp, uint32_t be) {
        if (!cbp) return 0;
        if ((cbp & ~0xFFFu) == (be & ~0xFFFu)) return be - cbp + 1;
        return (0x1000 - (cbp & 0xFFF)) + (be & 0xFFF) + 1;
    }

    // The device answering `addr` behind an enabled root port.
    UsbDevice* find_device(uint8_t addr) {
        for (uint32_t i = 0; i < num_ports; ++i)
            if (port_dev[i] && (port_status[i] & ohci::PS_PES))
                if (UsbDevice* d = port_dev[i]->find(addr)) return d;
        return nullptr;
    }

    void refresh_port(uint32_t i) {
        // No power switching (NPS) on the Xbox: ports are always powered.
        uint32_t& st = port_status[i];
        st |= ohci::PS_PPS;
        if (port_dev[i]) st |= ohci::PS_CCS | (port_dev[i]->low_speed ? ohci::PS_LSDA : 0);
        else st &= ~(ohci::PS_CCS | ohci::PS_PES | ohci::PS_LSDA);
    }

    void port_write(uint32_t i, uint32_t val) {
        uint32_t& st = port_status[i];
        st &= ~(val & ohci::PS_CHANGE_MASK);                          // write-1-to-clear changes
        if (val & 0x01) st &= ~ohci::PS_PES;                          // ClearPortEnable
        if ((val & 0x02) && (st & ohci::PS_CCS)) st |= ohci::PS_PES;  // SetPortEnable
        if ((val & 0x04) && (st & ohci::PS_CCS)) st |= ohci::PS_PSS;  // SetPortSuspend
        if ((val & 0x08) && (st & ohci::PS_PSS)) {                    // ClearSuspendStatus
            st &= ~ohci::PS_PSS;
            st |= ohci::PS_PSSC;
        }
        if ((val & 0x10) && (st & ohci::PS_CCS)) {                    // SetPortReset: done at once
            if (port_dev[i]) port_dev[i]->reset();
            st = (st & ~(ohci::PS_PRS | ohci::PS_PSS)) | ohci::PS_PES | ohci::PS_PRSC;
            regs[ohci::INTERRUPT_STATUS >> 2] |= ohci::INTR_RHSC;
        }
        if (st & ohci::PS_CHANGE_MASK) regs[ohci::INTERRUPT_STATUS >> 2] |= ohci::INTR_RHSC;
        update_irq();
    }

    // ---- schedule processing ----
    //
    // Bus time (USB 1.1 chapters 7 and 8): a transaction takes the bit
    // times of its packets on the wire and the gaps between them, and the
    // controller runs the lists in a frame's three sections (OHCI 6.3.2,
    // 6.4.1): control and bulk until FrameRemaining reaches PeriodicStart,
    // then the frame's periodic (interrupt) list to its end, then control
    // and bulk again until the end of the frame.  Control and bulk EDs are
    // served round robin, one transaction each visit, ControlBulkService
    // Ratio control EDs for each bulk ED (6.4.1.1.2, 6.4.1.2), under the
    // ControlListFilled / BulkListFilled protocol (7.2.2).  A full-speed
    // transaction starts only when its data bits fit the Largest Data
    // Packet Counter (FSLargestDataPacket, less 6 every 7 bit times), a
    // low-speed one only while FrameRemaining >= LSThreshold (6.4.4.3,
    // 6.4.4.4); a periodic list that cannot finish is a scheduling overrun
    // (6.5.1, SchedulingOverrunCount).  Each section runs at once when it
    // starts (at the frame boundary, at PeriodicStart); bus_bits counts the
    // bit times it used, so TDs retire at that tick rather than at their
    // own bit time.  Assumed (USB 1.1 gives ranges): every inter-packet gap
    // and device response 2 bit times (7.1.18's minimum), a missing device
    // timed out after 16 bit times (7.1.19's minimum), no cable delay.
    static constexpr uint32_t USB_GAP = 2, USB_TIMEOUT = 16, USB_LS = 8;   // bit times; low speed: 8 full-speed bits a bit
    static constexpr uint8_t PID_OUT = 0x1, PID_IN = 0x9, PID_SETUP = 0xD, PID_SOF = 0x5, PID_DATA0 = 0x3,
                             PID_DATA1 = 0xB, PID_ACK = 0x2, PID_NAK = 0xA, PID_STALL = 0xE;
    uint32_t bus_bits = 0;          // full-speed bit times used in this frame, from its start
    uint8_t  cb_left = 1;           // control EDs to serve before the next bulk ED
    bool     so_pending = false;    // a scheduling overrun, reported at the next frame start

    static uint8_t usb_crc5(uint32_t data) {                   // 11 bits, sent LSb first
        uint8_t crc = 0x1F;
        for (int i = 0; i < 11; ++i) crc = ((crc ^ (data >> i)) & 1) ? uint8_t((crc >> 1) ^ 0x14) : uint8_t(crc >> 1);
        return uint8_t(~crc & 0x1F);
    }
    static uint16_t usb_crc16(const uint8_t* p, uint32_t n) {
        uint16_t crc = 0xFFFF;
        for (uint32_t i = 0; i < n; ++i) {
            crc ^= p[i];
            for (int b = 0; b < 8; ++b) crc = (crc & 1) ? uint16_t((crc >> 1) ^ 0xA001) : uint16_t(crc >> 1);
        }
        return uint16_t(~crc);
    }
    // The bit times of a packet (at its own speed): SYNC, the PID and the
    // rest of `bytes` with bit stuffing (a 0 after six 1s, from the SYNC
    // on), and the EOP (SE0 two bit times, J one).
    static uint32_t packet_bits(const uint8_t* bytes, uint32_t n) {
        uint32_t ones = 1, stuffed = 0;                         // SYNC 00000001 ends with a 1
        for (uint32_t i = 0; i < n; ++i)
            for (int b = 0; b < 8; ++b) {
                if ((bytes[i] >> b) & 1) { if (++ones == 6) { ++stuffed; ones = 0; } }
                else ones = 0;
            }
        return 8 + 8 * n + stuffed + 3;
    }
    static uint8_t pid_byte(uint8_t pid) { return uint8_t(pid | ((~pid & 0xF) << 4)); }
    static uint32_t token_bits(uint8_t pid, uint32_t addr, uint32_t ep) {
        const uint32_t v = (addr & 0x7F) | (ep & 0xF) << 7;
        const uint32_t w = v | uint32_t(usb_crc5(v)) << 11;
        const uint8_t b[3] = { pid_byte(pid), uint8_t(w), uint8_t(w >> 8) };
        return packet_bits(b, 3);
    }
    static uint32_t data_bits(uint8_t pid, const uint8_t* data, uint32_t n) {
        uint8_t b[3 + 1023];
        b[0] = pid_byte(pid);
        if (n) memcpy(b + 1, data, n);
        const uint16_t crc = usb_crc16(data, n);
        b[1 + n] = uint8_t(crc); b[2 + n] = uint8_t(crc >> 8);
        return packet_bits(b, n + 3);
    }
    static uint32_t handshake_bits(uint8_t pid) { const uint8_t b = pid_byte(pid); return packet_bits(&b, 1); }
    // A packet the host sends, in full-speed bit times: to a low-speed
    // device after a PRE packet (SYNC and PID) and the hub's 4 bit times.
    static uint32_t host_packet(uint32_t bits, bool ls) { return ls ? 16 + 4 + bits * USB_LS : bits; }
    static uint32_t dev_packet(uint32_t bits, bool ls) { return ls ? bits * USB_LS : bits; }

    // Whether a transaction with `data_bytes` of data may start now.
    bool transaction_fits(bool ls, uint32_t data_bytes) const {
        if (bus_bits >= frame_fi) return false;
        const uint32_t fr = frame_fi - bus_bits;
        if (ls) return fr >= (regs[ohci::LS_THRESHOLD >> 2] & 0xFFF);
        const int64_t ldp = int64_t((regs[ohci::FM_INTERVAL >> 2] >> 16) & 0x7FFF) - int64_t(bus_bits) * 6 / 7;
        return int64_t(data_bytes) * 8 <= ldp;
    }

    // Retire `td` of `ed` with condition code `cc`, its current buffer
    // pointer `cbp` (0: all transferred) and data toggle.
    void retire_td(uint32_t ed, uint32_t td, uint32_t cc, uint32_t cbp, uint32_t toggle) {
        uint32_t tdw0 = rd32(td);
        tdw0 = (tdw0 & ~(0xFu << 28 | 3u << 26 | 3u << 24)) | (cc << 28) | (2u << 24) | (toggle << 24);
        wr32(td, tdw0);
        wr32(td + 4, cbp);
        const uint32_t next = rd32(td + 8) & ~0xFu;
        wr32(ed + 8, next | (toggle << 1) | (cc != ohci::CC_NOERROR ? 1u : 0u));   // halt on error
        wr32(td + 8, done_head);
        done_head = td;
        // Done Queue Interrupt Counter (6.4.4.6): an error clears it; else
        // a DelayInterrupt below it (111b: none wanted) loads it.
        const uint8_t di = (tdw0 >> 21) & 7;
        if (cc != ohci::CC_NOERROR) done_count = 0;
        else if (di != 7 && di < done_count) done_count = di;
    }

    // One transaction attempt from the head TD of `ed` (a general TD):
    // false when it may not start now (end of frame), else true (made,
    // whatever its outcome), with bus_bits advanced by its bus time.
    bool run_transaction(uint32_t ed, uint32_t td) {
        const uint32_t edw0 = rd32(ed);
        uint32_t tdw0 = rd32(td);
        const uint32_t cbp = rd32(td + 4), be = rd32(td + 12);
        const uint8_t fa = edw0 & 0x7F, en = (edw0 >> 7) & 0xF;
        const bool ls = (edw0 >> 13) & 1;
        uint32_t mps = (edw0 >> 16) & 0x7FF;
        if (mps > 1023) mps = 1023;
        uint32_t dir = (edw0 >> 11) & 3;                       // 1 OUT, 2 IN, else from the TD
        if (dir == 0 || dir == 3) dir = (tdw0 >> 19) & 3;      // 0 SETUP, 1 OUT, 2 IN
        const uint32_t left = buf_len(cbp, be);
        const uint32_t n = dir == 0 ? 8 : (left < mps ? left : mps);
        if (!transaction_fits(ls, dir == 2 ? mps : n)) return false;

        const uint32_t headp = rd32(ed + 8);
        uint32_t toggle = (tdw0 & (2u << 24)) ? (tdw0 >> 24) & 1 : (headp >> 1) & 1;
        const uint8_t data_pid = toggle ? PID_DATA1 : PID_DATA0;
        uint32_t bits = host_packet(token_bits(dir == 0 ? PID_SETUP : dir == 1 ? PID_OUT : PID_IN, fa, en), ls);
        UsbDevice* dev = find_device(fa);
        uint8_t buf[1024];
        uint32_t cc = ohci::CC_NOERROR;
        bool retire = false, nak = false, moved = false;
        uint32_t got = 0;
        if (dir != 2) {                                         // SETUP / OUT: the host's data, the device's handshake
            for (uint32_t i = 0; i < n; ++i) buf[i] = buf_rd(buf_pa(cbp, be, i));
            bits += USB_GAP * (ls ? USB_LS : 1) + host_packet(data_bits(dir == 0 ? PID_DATA0 : data_pid, buf, n), ls);
            if (!dev) {
                bits += USB_TIMEOUT * (ls ? USB_LS : 1);
                cc = ohci::CC_DEVICENOTRESPONDING;
            } else {
                const UsbStatus r = dir == 0 ? dev->setup(buf) : dev->out(en, buf, int(n));
                bits += USB_GAP * (ls ? USB_LS : 1) +
                        dev_packet(handshake_bits(r == UsbStatus::ack ? PID_ACK : r == UsbStatus::nak ? PID_NAK : PID_STALL), ls);
                if (r == UsbStatus::nak) nak = true;
                else if (r == UsbStatus::stall) { cc = ohci::CC_STALL; retire = true; }
                else { moved = true; got = n; retire = dir == 0 || n == left; }
            }
        } else {                                                // IN: the device's data or handshake, the host's ACK
            if (!dev) {
                bits += USB_TIMEOUT * (ls ? USB_LS : 1);
                cc = ohci::CC_DEVICENOTRESPONDING;
            } else {
                int len = 0;
                const UsbStatus r = dev->in(en, buf, int(mps ? mps : 8), len);
                if (r == UsbStatus::nak || r == UsbStatus::stall) {
                    bits += USB_GAP * (ls ? USB_LS : 1) + dev_packet(handshake_bits(r == UsbStatus::nak ? PID_NAK : PID_STALL), ls);
                    if (r == UsbStatus::nak) nak = true;
                    else { cc = ohci::CC_STALL; retire = true; }
                } else {
                    got = uint32_t(len < 0 ? 0 : len);
                    bits += USB_GAP * (ls ? USB_LS : 1) + dev_packet(data_bits(data_pid, buf, got), ls) +
                            USB_GAP * (ls ? USB_LS : 1) + host_packet(handshake_bits(PID_ACK), ls);
                    moved = true;
                    if (got > left) { cc = ohci::CC_DATAOVERRUN; retire = true; got = left; }
                    for (uint32_t i = 0; i < got; ++i) buf_wr(buf_pa(cbp, be, i), buf[i]);
                    if (!retire && (got < mps || got == left)) {
                        retire = true;                          // short packet or buffer full: the TD is done
                        if (got < left && !(tdw0 & (1u << 18))) cc = ohci::CC_DATAUNDERRUN;
                    }
                }
            }
        }
        bus_bits += bits + USB_GAP;
        if (nak) return true;                                   // no status writeback: try again later
        if (moved) {
            toggle ^= 1;
            if (cc == ohci::CC_DATAOVERRUN) toggle ^= 1;        // the overrun packet is not acknowledged
        }
        const uint32_t new_cbp = (!left || got >= left) ? 0 : buf_pa(cbp, be, got);   // 0: all transferred
        if (cc == ohci::CC_DEVICENOTRESPONDING) {               // a transmission error: up to 3 attempts (4.3.1.3.3)
            const uint32_t ec = ((tdw0 >> 26) & 3) + 1;
            if (ec < 3) {
                tdw0 = (tdw0 & ~(0xFu << 28 | 3u << 26)) | (cc << 28) | (ec << 26);
                wr32(td, tdw0);
                return true;
            }
            retire_td(ed, td, cc, cbp, toggle);
            return true;
        }
        if (retire) { retire_td(ed, td, cc, new_cbp, toggle); return true; }
        // More packets to go: the TD keeps its place with the new buffer
        // pointer and toggle, error count 0.
        tdw0 = (tdw0 & ~(3u << 26 | 3u << 24)) | (2u << 24) | (toggle << 24);
        wr32(td, tdw0);
        wr32(td + 4, new_cbp);
        return true;
    }

    // The head TD of `ed`, if the ED is to be served (not skipped,
    // halted, isochronous or empty); 0 otherwise.
    uint32_t ed_head_td(uint32_t ed) const {
        const uint32_t w0 = rd32(ed);
        if (w0 & (3u << 14)) return 0;                          // sKip, Format (isochronous)
        const uint32_t headp = rd32(ed + 8), tailp = rd32(ed + 4) & ~0xFu;
        if ((headp & 1) || (headp & ~0xFu) == tailp) return 0;  // halted or empty
        return headp & ~0xFu;
    }

    // Serve the next ED of the control (0) or bulk (1) list: 1 a
    // transaction was made, 0 nothing to do on the list (no TD, or the
    // list stopped: its Filled bit clear at the head), -1 the transaction
    // does not fit before the end of the frame.
    int serve_list(int which) {
        const uint32_t en_bit = which ? ohci::CTRL_BLE : ohci::CTRL_CLE;
        const uint32_t filled = which ? ohci::CMD_BLF : ohci::CMD_CLF;
        const uint32_t head_reg = which ? ohci::BULK_HEAD_ED : ohci::CONTROL_HEAD_ED;
        const uint32_t cur_reg = which ? ohci::BULK_CURRENT_ED : ohci::CONTROL_CURRENT_ED;
        if (!(regs[ohci::CONTROL >> 2] & en_bit)) return 0;
        uint32_t& cmd = regs[ohci::COMMAND_STATUS >> 2];
        uint32_t ed = regs[cur_reg >> 2] & ~0xFu;
        for (int heads = 0, guard = 0; guard < 512; ++guard) {
            if (!ed) {                                          // at the head: only while Filled
                if (!(cmd & filled) || heads++ >= 2) { regs[cur_reg >> 2] = 0; return 0; }
                cmd &= ~filled;
                ed = regs[head_reg >> 2] & ~0xFu;
                if (!ed) { regs[cur_reg >> 2] = 0; return 0; }
            }
            const uint32_t next = rd32(ed + 12) & ~0xFu;
            if (const uint32_t td = ed_head_td(ed)) {
                cmd |= filled;                                  // a TD found: the list stays filled
                if (!run_transaction(ed, td)) { regs[cur_reg >> 2] = ed; return -1; }
                regs[cur_reg >> 2] = next;
                return 1;
            }
            ed = next;
        }
        regs[cur_reg >> 2] = 0;
        return 0;
    }

    // Control and bulk (sections 1 and 3) until `limit` bit times into the
    // frame or nothing is left to do.
    void run_nonperiodic(uint32_t limit) {
        const uint8_t ratio = uint8_t((regs[ohci::CONTROL >> 2] & ohci::CTRL_CBSR_MASK) + 1);
        for (int guard = 0; guard < 4096 && bus_bits < limit; ++guard) {
            int r;
            if (cb_left) {
                r = serve_list(0);
                if (r == 1) { --cb_left; continue; }
                if (r < 0) return;
                r = serve_list(1);                              // control has nothing: bulk meanwhile
                if (r == 1) continue;
                return;                                         // neither list has work (or room)
            }
            r = serve_list(1);
            if (r < 0) return;
            cb_left = ratio;                                    // a bulk ED served (or none to serve)
            if (r == 0 && serve_list(0) != 1) return;
            if (r == 0) --cb_left;
        }
    }

    // The frame's periodic list (section 2): each interrupt ED once; one
    // that does not fit before the end of the frame is a scheduling
    // overrun.  The isochronous EDs behind it are not run.
    void run_periodic_list() {
        const uint32_t hcca = regs[ohci::HCCA >> 2] & ~0xFFu;
        if (!hcca || !(regs[ohci::CONTROL >> 2] & ohci::CTRL_PLE)) return;
        uint32_t ed = rd32(hcca + 4 * (regs[ohci::FM_NUMBER >> 2] & 31)) & ~0xFu;
        for (int guard = 0; ed && guard < 256; ++guard) {
            regs[ohci::PERIOD_CURRENT_ED >> 2] = ed;
            if (const uint32_t td = ed_head_td(ed)) {
                if (!run_transaction(ed, td)) {
                    so_pending = true;                          // the periodic list cannot finish
                    uint32_t& cmd = regs[ohci::COMMAND_STATUS >> 2];
                    cmd = (cmd & ~0x30000u) | ((((cmd >> 16) & 3) + 1) & 3) << 16;   // SchedulingOverrunCount
                    break;
                }
            }
            ed = rd32(ed + 12) & ~0xFu;
        }
        regs[ohci::PERIOD_CURRENT_ED >> 2] = 0;
    }

    // From FrameRemaining reaching PeriodicStart: the periodic list, then
    // control and bulk to the end of the frame (sections 2 and 3).
    void run_periodic() {
        const uint64_t ps_bits = periodic_start_units() / OHCI_BIT_UNITS;
        if (bus_bits < ps_bits) bus_bits = uint32_t(ps_bits);
        run_periodic_list();
        run_nonperiodic(frame_fi);
        update_irq();
    }

    // A frame boundary (FrameRemaining 0 -> FrameInterval).
    void frame() {
        if (!operational()) return;
        const uint32_t hcca = regs[ohci::HCCA >> 2] & ~0xFFu;
        uint32_t& status = regs[ohci::INTERRUPT_STATUS >> 2];

        // End of the frame (6.4.5.1): with the Done Queue Interrupt Counter
        // at 0 and WritebackDoneHead clear, HcDoneHead goes to HccaDoneHead
        // (LSb: another enabled interrupt is pending) and the counter to
        // 111b; otherwise the counter counts down (not from 111b or 0).
        if (done_count == 0 && !(status & ohci::INTR_WDH)) {
            if (done_head && hcca) {
                const uint32_t others = status & regs[ohci::INTERRUPT_ENABLE >> 2] & ~ohci::INTR_WDH & ~ohci::INTR_MIE;
                wr32(hcca + 0x84, done_head | (others ? 1u : 0u));
                regs[ohci::DONE_HEAD >> 2] = 0;
                done_head = 0;
                status |= ohci::INTR_WDH;
            }
            done_count = 7;
        } else if (done_count != 7 && done_count != 0) {
            --done_count;
        }

        // The new frame: FrameInterval and its toggle loaded, FrameNumber
        // incremented and written to HccaFrameNumber (HccaPad1 = 0), then
        // StartOfFrame (and FrameNumberOverflow when bit 15 changed).
        frame_fi = regs[ohci::FM_INTERVAL >> 2] & 0x3FFF;
        frame_frt = regs[ohci::FM_INTERVAL >> 2] & 0x80000000u;
        uint32_t& fn = regs[ohci::FM_NUMBER >> 2];
        const uint32_t old_fn = fn;
        fn = (fn + 1) & 0xFFFF;
        if (hcca) { wr16(hcca + 0x80, (uint16_t)fn); wr16(hcca + 0x82, 0); }
        if (((old_fn ^ fn) & 0x8000) || fno_pending) status |= ohci::INTR_FNO;
        fno_pending = false;
        if (so_pending) { status |= ohci::INTR_SO; so_pending = false; }   // after the HccaFrameNumber update (6.5.1)
        status |= ohci::INTR_SF;
        ++frame_counter;
        for (uint32_t i = 0; i < num_ports; ++i)
            if (port_dev[i] && (port_status[i] & ohci::PS_PES)) port_dev[i]->frame();

        // Section 1: the SOF token, then control and bulk until
        // FrameRemaining reaches PeriodicStart (the periodic list runs from
        // there, tick).
        {
            const uint32_t v = fn & 0x7FF, w = v | uint32_t(usb_crc5(v)) << 11;
            const uint8_t sof[3] = { pid_byte(PID_SOF), uint8_t(w), uint8_t(w >> 8) };
            bus_bits = packet_bits(sof, 3) + USB_GAP;
        }
        run_nonperiodic(uint32_t(periodic_start_units() / OHCI_BIT_UNITS));
        periodic_done = false;
        update_irq();
    }
};

// ============================== MMIO =======================================

inline uint32_t ohci_read(uint32_t pa, unsigned /*size*/, void* user) {
    auto* s = static_cast<OhciState*>(user);
    const uint32_t off = pa & 0xFFF;
    if (off == ohci::FM_REMAINING) return s->fm_remaining();
    if (off >= ohci::RH_PORT_STATUS0 && off < ohci::RH_PORT_STATUS0 + 4 * s->num_ports)
        return s->port_status[(off - ohci::RH_PORT_STATUS0) / 4];
    if (off == ohci::DONE_HEAD) return s->done_head;
    if (off >= sizeof(s->regs)) return 0;
    return s->regs[off >> 2];
}

inline void ohci_write(uint32_t pa, uint32_t val, unsigned /*size*/, void* user) {
    auto* s = static_cast<OhciState*>(user);
    const uint32_t off = pa & 0xFFF;
    if (off >= ohci::RH_PORT_STATUS0 && off < ohci::RH_PORT_STATUS0 + 4 * s->num_ports) {
        s->port_write((off - ohci::RH_PORT_STATUS0) / 4, val);
        return;
    }
    if (off >= sizeof(s->regs)) return;
    uint32_t& r = s->regs[off >> 2];
    switch (off) {
    case ohci::REVISION:
    case ohci::FM_REMAINING:
    case ohci::FM_NUMBER:
    case ohci::DONE_HEAD:
    case ohci::PERIOD_CURRENT_ED:
        return;                                        // read-only
    case ohci::CONTROL: {
        const bool was_oper = s->operational();
        r = val & 0x7FF;
        if (!was_oper && s->operational()) s->enter_operational();
        break;
    }
    case ohci::COMMAND_STATUS:
        if (val & ohci::CMD_HCR) {                      // software reset: back to suspend, registers reset
            const uint32_t ports = s->num_ports;
            UsbDevice* devs[OhciState::kMaxPorts];
            memcpy(devs, s->port_dev, sizeof(devs));
            const uint32_t ra = s->regs[ohci::RH_DESCRIPTOR_A >> 2], rb = s->regs[ohci::RH_DESCRIPTOR_B >> 2];
            uint32_t ps[OhciState::kMaxPorts];
            memcpy(ps, s->port_status, sizeof(ps));
            s->init(ports);
            // The root hub is not reset by HCR: its ports and descriptors stay.
            memcpy(s->port_dev, devs, sizeof(devs));
            memcpy(s->port_status, ps, sizeof(ps));
            s->regs[ohci::RH_DESCRIPTOR_A >> 2] = ra;
            s->regs[ohci::RH_DESCRIPTOR_B >> 2] = rb;
            s->regs[ohci::CONTROL >> 2] = ohci::CTRL_HCFS_SUSPEND;
            val &= ~ohci::CMD_HCR;
        }
        r |= val & (ohci::CMD_CLF | ohci::CMD_BLF | 0x08);   // CLF, BLF, OCR
        break;
    case ohci::INTERRUPT_STATUS:
        r &= ~val;                                      // write-1-to-clear
        break;
    case ohci::INTERRUPT_ENABLE:
        r |= val;
        break;
    case ohci::INTERRUPT_DISABLE:
        s->regs[ohci::INTERRUPT_ENABLE >> 2] &= ~val;
        break;
    case ohci::HCCA:
        r = val & ~0xFFu;
        break;
    case ohci::CONTROL_HEAD_ED:
    case ohci::CONTROL_CURRENT_ED:
    case ohci::BULK_HEAD_ED:
    case ohci::BULK_CURRENT_ED:
        r = val & ~0xFu;
        break;
    case ohci::FM_INTERVAL:
        r = val & 0xFFFF3FFFu;
        break;
    case ohci::PERIODIC_START:
        r = val & 0x3FFF;
        break;
    case ohci::LS_THRESHOLD:
        r = val & 0xFFF;
        break;
    case ohci::RH_DESCRIPTOR_A:
        r = (r & 0xFF) | (val & 0xFF001F00u);           // NDP read-only
        break;
    case ohci::RH_STATUS:
        // LPS/LPSC/OCIC/CRWE: no power switching; clear-remote-wakeup ignored.
        r = (r & ~0x00020000u) & ~(val & 0x00020000u);
        break;
    default:
        r = val;
        break;
    }
    s->update_irq();
}

} // namespace xbox
