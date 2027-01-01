// Devices in controller ports instead of the controller
// (XboxOptions::port_devices): the Steel Battalion controller, host USB
// devices passed through.
#include "xbox_system.hpp"
#include "devices/usb/host_libusb.hpp"

#include <cstdio>
#include <sstream>

namespace systems::inline microsoft::xbox {

bool xbox_plug_port_devices(XboxHardware* hw, const std::string& spec, std::string& err) {
    bool ok = true;
    std::stringstream list(spec);
    for (std::string item; std::getline(list, item, ',');) {
        int port = 0, used = 0;
        if (std::sscanf(item.c_str(), "%d:%n", &port, &used) != 1 || used == 0 || port < 1 || port > XBOX_PAD_PORTS) {
            err += "'" + item + "': not PORT:KIND with port 1-4; ";
            ok = false;
            continue;
        }
        const std::string kind = item.substr(size_t(used));
        if (kind == "sbc") {
            auto d = std::make_unique<device::usb::SteelBattalion>();
            d->input = &hw->sbc;
            xbox_port_set_device(hw, port - 1, std::move(d));
            xlog::print(xlog::Level::info, "[usb] port %d: Steel Battalion controller\n", port);
        } else if (unsigned vid = 0, pid = 0; std::sscanf(kind.c_str(), "usb:%x:%x", &vid, &pid) == 2) {
            std::string why;
            auto host = device::usb::open_host_usb(uint16_t(vid), uint16_t(pid), why);
            if (!host) { err += "'" + item + "': " + why + "; "; ok = false; continue; }
            xbox_port_set_device(hw, port - 1, std::make_unique<device::usb::UsbPassthrough>(std::move(host)));
            xlog::print(xlog::Level::info, "[usb] port %d: host device %04x:%04x passed through (libusb %s)\n",
                        port, vid, pid, device::usb::host_usb_version().c_str());
        } else {
            err += "'" + item + "': unknown device; ";
            ok = false;
        }
    }
    return ok;
}

} // namespace systems::inline microsoft::xbox
