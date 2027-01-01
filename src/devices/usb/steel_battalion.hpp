#pragma once
// ---------------------------------------------------------------------------
// steel_battalion.hpp — the Steel Battalion controller (Capcom, 0A7B:D000):
// an XID device of its own type with 40 buttons, an aiming stick, a
// rotation lever, a sight-change stick, three pedals, a tuner dial and a
// gear lever, and an LED behind most buttons.
//
// Descriptors and report layout: xboxdevwiki "Xbox Input Devices", section
// "Steel Battalion Controller" (revision 7426).  Each field below says
// where it comes from: "public" (that page) or "observed" (what Steel
// Battalion: Line of Contact asks for and does with it in Xermu).
// Observed: the title finds it straight on a controller port (no hub),
// reads the device, configuration and XID descriptors and one GET_REPORT
// (26 bytes), then sends 22-byte output reports on endpoint 1 OUT; report
// byte 2 bit 0 (main weapon) gets it past its title screen.  Not observed
// yet: the other inputs; doc/design/steel-battalion.md has the details.
// ---------------------------------------------------------------------------
#include "devices/usb/usb_device.hpp"
#include <cstdint>
#include <cstring>

namespace device::usb {

// The controller's state, as the frontend sets it (no mapping here).
struct SbcInput {
    uint64_t buttons = 0;          // bit n = report byte 2 + n / 8, bit n % 8 (SBC_* below)
    uint16_t aim_x = 0x8000, aim_y = 0x8000;   // 0 left / top .. 0xFFFF right / bottom
    int16_t  rotation = 0;         // rotation lever, -0x7FFF .. 0x7FFF
    int16_t  sight_x = 0, sight_y = 0;   // sight-change stick, - = left / top
    uint16_t pedal[3] = {};        // left, middle, right
    uint8_t  tuner = 0;            // 0 (9 o'clock) .. 12 (6 o'clock)
    int8_t   gear = -1;            // -2 R, -1 N, 1..5, 0 between gears
    // Written by the title (output report bytes 2..21 as sent): a 4-bit
    // level per LED in bytes 2..20, both nibbles (observed: levels 0-F,
    // fading, byte 21 always 0).  Which nibble drives which LED: public
    // list, order not established.
    uint8_t  leds[20] = {};
};

// Button bits (public): report byte 2 bit 0 is SBC_MAIN_WEAPON, byte 6
// bit 6 SBC_TOGGLE_VT_LOCATION.
enum : int {
    SBC_MAIN_WEAPON, SBC_FIRE, SBC_LOCK_ON, SBC_EJECT, SBC_COCKPIT_HATCH, SBC_IGNITION, SBC_START,
    SBC_MULTIMON_OPEN_CLOSE,
    SBC_MULTIMON_MAP_ZOOM, SBC_MULTIMON_MODE_SELECT, SBC_MULTIMON_SUB_MONITOR, SBC_MAIN_ZOOM_IN,
    SBC_MAIN_ZOOM_OUT, SBC_FSS, SBC_MANIPULATOR, SBC_LINE_COLOR,
    SBC_WASHING, SBC_EXTINGUISHER, SBC_CHAFF, SBC_TANK_DETACH, SBC_OVERRIDE, SBC_NIGHT_SCOPE,
    SBC_F1, SBC_F2,
    SBC_F3, SBC_WEAPON_MAIN, SBC_WEAPON_SUB, SBC_WEAPON_MAGAZINE, SBC_COMM1, SBC_COMM2, SBC_COMM3,
    SBC_COMM4,
    SBC_COMM5, SBC_SIGHT_CHANGE, SBC_TOGGLE_FILTER, SBC_TOGGLE_OXYGEN, SBC_TOGGLE_FUEL_FLOW,
    SBC_TOGGLE_BUFFER_MATERIAL, SBC_TOGGLE_VT_LOCATION,
    SBC_BUTTON_COUNT
};

struct SteelBattalion : UsbDevice {
    SbcInput* input = nullptr;

    static constexpr int kInReport = 26, kOutReport = 22;   // public (XID descriptor)
    static constexpr uint8_t kEpIn = 0x82, kEpOut = 0x01;   // public; OUT on 1 observed

    static constexpr uint8_t kDevice[18] = {     // public
        18, usb::DT_DEVICE, 0x10, 0x01,   // USB 1.10
        0x00, 0x00, 0x00, 0x08,           // class per interface; EP0 8 bytes
        0x7B, 0x0A, 0x00, 0xD0,           // 0A7B:D000
        0x00, 0x01, 0, 0, 0, 1,           // bcdDevice 1.00, no strings, 1 configuration
    };
    static constexpr uint8_t kConfig[32] = {     // public
        9, usb::DT_CONFIG, 32, 0, 1, 1, 0, 0x80, 250,          // 1 interface, bus powered, 500 mA
        9, 4, 0, 0, 2, 0x58, 0x42, 0x00, 0,                    // interface 0: XID
        7, 5, kEpIn, 0x03, 0x20, 0x00, 4,                      // EP2 IN, interrupt, 32 bytes, 4 ms
        7, 5, kEpOut, 0x03, 0x20, 0x00, 4,                     // EP1 OUT, interrupt, 32 bytes, 4 ms
    };
    static constexpr uint8_t kXid[16] = {        // public: XID 1.00, type 0x80 subtype 1
        16, usb::DT_XID, 0x00, 0x01, 0x80, 0x01, kInReport, kOutReport,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };

    // Input report offsets.  Public: the buttons and the five 16-bit axes.
    // PEDAL_AT, TUNER_AT and GEAR_AT: see doc/design/steel-battalion.md
    // (the public layout puts the pedals on top of the tuner byte).
    static constexpr int BUTTONS_AT = 2, AIM_X_AT = 9, AIM_Y_AT = 11, ROTATION_AT = 13,
                         SIGHT_X_AT = 15, SIGHT_Y_AT = 17, PEDAL_AT = 19, TUNER_AT = 24, GEAR_AT = 25;

    void input_report(uint8_t r[kInReport]) const {
        SbcInput none;
        const SbcInput& p = input ? *input : none;
        memset(r, 0, kInReport);
        r[0] = 0; r[1] = kInReport;
        for (int i = 0; i < 5; ++i) r[BUTTONS_AT + i] = uint8_t(p.buttons >> (8 * i));
        put16(r + AIM_X_AT, p.aim_x);
        put16(r + AIM_Y_AT, p.aim_y);
        put16(r + ROTATION_AT, uint16_t(p.rotation));
        put16(r + SIGHT_X_AT, uint16_t(p.sight_x));
        put16(r + SIGHT_Y_AT, uint16_t(p.sight_y));
        for (int i = 0; i < 3; ++i) put16(r + PEDAL_AT + 2 * i, p.pedal[i]);
        r[TUNER_AT] = uint8_t((r[TUNER_AT] & 0xF0) | (p.tuner & 0x0F));
        r[GEAR_AT] = uint8_t(p.gear);
    }
    void output_report(const uint8_t* r, int len) {
        if (!input || len < 2) return;
        const int n = len - 2 < int(sizeof(input->leds)) ? len - 2 : int(sizeof(input->leds));
        memcpy(input->leds, r + 2, size_t(n));
    }

protected:
    static void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }

    int descriptor(uint8_t type, uint8_t, uint8_t* data, int max) override {
        if (type == usb::DT_DEVICE) return usb_put(data, max, kDevice, sizeof(kDevice));
        if (type == usb::DT_CONFIG) return usb_put(data, max, kConfig, sizeof(kConfig));
        return -1;
    }
    // The XID requests, as on the gamepad (xid_gamepad.hpp).
    int control(const uint8_t s[8], uint8_t* data, int len) override {
        const uint8_t type = s[0] & usb::TYPE_MASK, req = s[1];
        const uint16_t value = uint16_t(s[2] | (s[3] << 8));
        if ((s[0] & usb::RECIP_MASK) == usb::RECIP_INTERFACE) {
            if (type == usb::TYPE_VENDOR && req == usb::GET_DESCRIPTOR && value == 0x4200)
                return usb_put(data, len, kXid, sizeof(kXid));
            if (type == usb::TYPE_VENDOR && req == 1 && (value == 0x0100 || value == 0x0200)) {
                uint8_t c[kInReport];                                // capabilities: all bits
                const int n = value == 0x0100 ? kInReport : kOutReport;
                memset(c, 0xFF, sizeof(c));
                c[0] = 0; c[1] = uint8_t(n);
                return usb_put(data, len, c, n);
            }
            if (type == usb::TYPE_CLASS && req == 0x01 && value == 0x0100) {   // GET_REPORT
                uint8_t r[kInReport];
                input_report(r);
                return usb_put(data, len, r, sizeof(r));
            }
            if (type == usb::TYPE_CLASS && req == 0x09 && value == 0x0200) {   // SET_REPORT
                output_report(data, len);
                return 0;
            }
            return -1;
        }
        return UsbDevice::control(s, data, len);
    }
    UsbStatus data_in(uint8_t ep, uint8_t* buf, int max, int& len) override {
        len = 0;
        if (ep != (kEpIn & 0x0F) || !configuration) return UsbStatus::stall;
        uint8_t r[kInReport];
        input_report(r);
        len = max < kInReport ? max : kInReport;
        memcpy(buf, r, size_t(len));
        return UsbStatus::ack;
    }
    UsbStatus data_out(uint8_t ep, const uint8_t* buf, int len) override {
        if (ep != kEpOut || !configuration) return UsbStatus::stall;
        output_report(buf, len);
        return UsbStatus::ack;
    }
};

} // namespace device::usb
