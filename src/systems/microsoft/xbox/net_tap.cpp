// net_tap.cpp — opening a host tap device for bridged networking (net_tap.hpp).
#include "systems/microsoft/xbox/net_tap.hpp"

#ifdef __linux__
#  include <fcntl.h>
#  include <linux/if.h>
#  include <linux/if_tun.h>
#  include <sys/ioctl.h>
#  include <fstream>
#endif

namespace systems::inline microsoft::xbox {

#ifdef __linux__
int open_tap(const std::string& name, std::string& err) {
    if (name.empty() || name.size() >= IFNAMSIZ) {
        err = "a tap device name has 1 to " + std::to_string(IFNAMSIZ - 1) + " characters";
        return -1;
    }
    // Only an existing device: asking the tun driver for a name it does not
    // know would try to create one.
    std::ifstream flags_file("/sys/class/net/" + name + "/tun_flags");
    unsigned flags = 0;
    if (!(flags_file >> std::hex >> flags)) {
        err = "there is no tap device " + name + " (doc/design/xbox-machine.md, bridged networking: ip tuntap add dev " + name +
              " mode tap user $USER, then add it to a bridge)";
        return -1;
    }
    if (!(flags & IFF_TAP)) {
        err = name + " is a tun device (IP packets), not a tap (Ethernet frames)";
        return -1;
    }
    const int fd = ::open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        err = std::string("cannot open /dev/net/tun: ") + std::strerror(errno);
        return -1;
    }
    ifreq ifr{};
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    std::memcpy(ifr.ifr_name, name.c_str(), name.size());
    if (::ioctl(fd, TUNSETIFF, &ifr) < 0) {
        err = name + ": " + std::strerror(errno) + " (is it yours? ip tuntap add dev " + name +
              " mode tap user $USER; without multi_queue)";
        ::close(fd);
        return -1;
    }
    return fd;
}

std::unique_ptr<NetBackend> make_tap_bridge(NvNetState& nic, const std::string& name, std::string& err) {
    const int fd = open_tap(name, err);
    if (fd < 0) return nullptr;
    auto link = std::make_unique<FdFrameLink>(fd);
    link->deliver = [&nic](const uint8_t* f, size_t n) { nic.deliver(f, n); };
    nic.external_wire = true;
    link->start();
    return link;
}
#else
#  ifndef _WIN32
int open_tap(const std::string&, std::string& err) {
    err = "tap devices are opened on Linux only so far";
    return -1;
}
#  endif
std::unique_ptr<NetBackend> make_tap_bridge(NvNetState&, const std::string&, std::string& err) {
    err = "bridged networking (XERMU_NET=tap:NAME) is Linux-only so far (doc/design/xbox-machine.md)";
    return nullptr;
}
#endif

} // namespace systems::xbox
