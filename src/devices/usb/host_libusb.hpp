#pragma once
// ---------------------------------------------------------------------------
// host_libusb.hpp — host USB devices through libusb-1.0, loaded at run time
// (dlopen "libusb-1.0.so.0"), so Xermu neither links nor needs it unless a
// device is passed through.  Linux so far; elsewhere open_host_usb fails.
//
// The device must be accessible to the user: a udev rule the user adds
// (doc/guide/controls.md, "USB passthrough"); Xermu changes nothing on the
// system.  A kernel driver bound to an interface is detached while Xermu
// holds it (libusb's auto-detach) and reattached after.
// ---------------------------------------------------------------------------
#include "devices/usb/usb_passthrough.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace device::usb {

// The first host device with this vendor and product id, opened; null and
// `err` when libusb or the device is not there or cannot be opened.
std::unique_ptr<HostUsbDevice> open_host_usb(uint16_t vid, uint16_t pid, std::string& err);

// libusb's version ("1.0.26"), or "" when it cannot be loaded.
std::string host_usb_version();

} // namespace device::usb
