#pragma once
// The Xbox controller: an internal 3-port hub (usb_hub.hpp) with the XID
// gamepad on its port 1, and the frontend's input for each controller port.
// Reference: xemu's XID gamepad (hw/xbox/xid*.c) for the XID requests and
// reports.
#include "devices/usb/usb_hub.hpp"
#include <cstdint>
#include <cstring>

namespace device::usb {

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

// The Xbox controller as plugged into a port: its hub with the gamepad on
// hub port 1.
struct XboxController {
    Hub     hub;
    XidGamepad pad;
    explicit XboxController(XboxPadInput* in) { pad.pad = in; hub.attach(0, &pad); }
};

template<class Ar> void state(Ar& ar, XboxController& c) { ar(c.hub, static_cast<UsbDevice&>(c.pad)); }

} // namespace device::usb
