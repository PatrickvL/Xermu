// host_libusb.cpp — HostUsbDevice over libusb-1.0, loaded with dlopen
// (host_libusb.hpp).  Only the calls used here are declared, with the
// types of libusb 1.0's API.
#include "devices/usb/host_libusb.hpp"

#if defined(__linux__)
#  include <dlfcn.h>
#endif
#include <cstdio>
#include <type_traits>

namespace device::usb {

#if defined(__linux__)
namespace {

struct LibusbVersion { uint16_t major, minor, micro, nano; const char* rc; const char* describe; };
constexpr int kSpeedLow = 1;            // LIBUSB_SPEED_LOW
constexpr int kErrorTimeout = -7;       // LIBUSB_ERROR_TIMEOUT
constexpr unsigned kControlTimeoutMs = 1000;

struct Libusb {
    void* ctx = nullptr;
    int  (*init)(void**) = nullptr;
    void* (*open_vid_pid)(void*, uint16_t, uint16_t) = nullptr;
    void (*close)(void*) = nullptr;
    int  (*auto_detach)(void*, int) = nullptr;
    int  (*set_configuration)(void*, int) = nullptr;
    int  (*claim_interface)(void*, int) = nullptr;
    int  (*release_interface)(void*, int) = nullptr;
    int  (*control_transfer)(void*, uint8_t, uint8_t, uint16_t, uint16_t, unsigned char*, uint16_t, unsigned) = nullptr;
    int  (*interrupt_transfer)(void*, unsigned char, unsigned char*, int, int*, unsigned) = nullptr;
    void* (*get_device)(void*) = nullptr;
    int  (*get_device_speed)(void*) = nullptr;
    const LibusbVersion* (*get_version)() = nullptr;
    bool ok = false;

    Libusb() {
        void* lib = dlopen("libusb-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        const auto sym = [lib](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            return fn != nullptr;
        };
        ok = sym(init, "libusb_init") && sym(open_vid_pid, "libusb_open_device_with_vid_pid") &&
             sym(close, "libusb_close") && sym(auto_detach, "libusb_set_auto_detach_kernel_driver") &&
             sym(set_configuration, "libusb_set_configuration") && sym(claim_interface, "libusb_claim_interface") &&
             sym(release_interface, "libusb_release_interface") && sym(control_transfer, "libusb_control_transfer") &&
             sym(interrupt_transfer, "libusb_interrupt_transfer") && sym(get_device, "libusb_get_device") &&
             sym(get_device_speed, "libusb_get_device_speed") && sym(get_version, "libusb_get_version") &&
             init(&ctx) == 0;
    }
};

Libusb& libusb() {
    static Libusb l;   // loaded once, kept for the process (devices may outlive any owner)
    return l;
}

class LibusbDevice : public HostUsbDevice {
public:
    explicit LibusbDevice(void* h) : h_(h) {
        libusb().auto_detach(h_, 1);
        low_ = libusb().get_device_speed(libusb().get_device(h_)) == kSpeedLow;
    }
    ~LibusbDevice() override { libusb().close(h_); }
    bool low_speed() const override { return low_; }
    int control(uint8_t rt, uint8_t req, uint16_t value, uint16_t index, uint8_t* data, uint16_t len) override {
        const int n = libusb().control_transfer(h_, rt, req, value, index, data, len, kControlTimeoutMs);
        return n < 0 ? -1 : n;
    }
    bool set_configuration(uint8_t config) override { return libusb().set_configuration(h_, config ? config : -1) == 0; }
    bool claim_interface(uint8_t iface) override { return libusb().claim_interface(h_, iface) == 0; }
    void release_interface(uint8_t iface) override { libusb().release_interface(h_, iface); }
    int interrupt(uint8_t ep, uint8_t* data, int len, unsigned timeout_ms) override {
        int done = 0;
        const int r = libusb().interrupt_transfer(h_, ep, data, len, &done, timeout_ms);
        if (r == 0 || r == kErrorTimeout) return done;
        return -1;
    }
private:
    void* h_;
    bool low_ = false;
};

} // namespace

std::unique_ptr<HostUsbDevice> open_host_usb(uint16_t vid, uint16_t pid, std::string& err) {
    Libusb& l = libusb();
    if (!l.ok) { err = "libusb-1.0 (libusb-1.0.so.0) is not available"; return nullptr; }
    void* h = l.open_vid_pid(l.ctx, vid, pid);
    if (!h) {
        char b[160];
        snprintf(b, sizeof b, "no accessible USB device %04x:%04x (not plugged in, or no udev rule for this user)", vid, pid);
        err = b;
        return nullptr;
    }
    return std::make_unique<LibusbDevice>(h);
}

std::string host_usb_version() {
    Libusb& l = libusb();
    if (!l.ok) return {};
    const LibusbVersion* v = l.get_version();
    char b[32];
    snprintf(b, sizeof b, "%u.%u.%u", v->major, v->minor, v->micro);
    return b;
}

#else

std::unique_ptr<HostUsbDevice> open_host_usb(uint16_t, uint16_t, std::string& err) {
    err = "USB passthrough is not available on this platform yet";
    return nullptr;
}
std::string host_usb_version() { return {}; }

#endif

} // namespace device::usb
