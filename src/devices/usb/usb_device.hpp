#pragma once
// USB 1.1 functions as an OHCI host controller (ohci.hpp) reaches them:
// UsbDevice (endpoint 0 and the standard requests; the hub class:
// usb_hub.hpp).  References: USB 1.1 chapters 9 and 11.
#include <cstdint>
#include <cstring>

namespace device::usb {

// ========================= USB device model ================================

// bmRequestType parts
static constexpr uint8_t DIR_IN = 0x80;
static constexpr uint8_t TYPE_MASK = 0x60, TYPE_STANDARD = 0x00, TYPE_CLASS = 0x20, TYPE_VENDOR = 0x40;
static constexpr uint8_t RECIP_MASK = 0x1F, RECIP_DEVICE = 0, RECIP_INTERFACE = 1, RECIP_ENDPOINT = 2, RECIP_OTHER = 3;
// Standard requests
static constexpr uint8_t GET_STATUS = 0, CLEAR_FEATURE = 1, SET_FEATURE = 3, SET_ADDRESS = 5,
                         GET_DESCRIPTOR = 6, SET_DESCRIPTOR = 7, GET_CONFIGURATION = 8,
                         SET_CONFIGURATION = 9, GET_INTERFACE = 10, SET_INTERFACE = 11;
static constexpr uint8_t DT_DEVICE = 1, DT_CONFIG = 2, DT_STRING = 3, DT_HUB = 0x29, DT_XID = 0x42;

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
    // A host device behind it (passthrough): what to name in a save's
    // refusal (its host handles are not guest state), else null.
    virtual const char* host_device() const { return nullptr; }

    // Save states (doc/design/save-states.md): the address, configuration
    // and the control pipe's stage.
    template<class Ar> friend void state(Ar& ar, UsbDevice& d) {
        ar(d.address, d.configuration, d.low_speed, d.ctl_stage, d.ctl_setup, d.ctl_buf, d.ctl_len, d.ctl_pos,
           d.pending_address);
    }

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
        if (n > 0) memcpy(buf, ctl_buf + ctl_pos, n);   // (a zero-length packet may carry no buffer)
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
        if (n > 0) memcpy(ctl_buf + ctl_len, buf, n);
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

} // namespace device::usb
