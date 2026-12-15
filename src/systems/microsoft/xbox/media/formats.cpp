// media/formats.cpp — the Xbox formats and launch rules, registered with
// the VFS's format registry (vfs/format_registry.hpp).
#include "systems/microsoft/xbox/media/disc.hpp"

#include <iterator>

namespace systems::inline microsoft::xbox::media {

using namespace vfs;

namespace {

// An XDVDFS disc: in a volume wrapper (CCI, CSO: Xbox formats, whatever
// they hold) or with an XDVDFS volume in one of the disc layouts.
bool xdvdfs_disc(const File& f) {
    uint8_t head[FormatRegistry::HEAD_BYTES] = {};
    const size_t n = f.read(0, head, sizeof head);
    const format_descriptor_t* wrapper = FormatRegistry::instance().identify(head, n, f.size(), nullptr);
    uint64_t base;
    return (wrapper && wrapper->open) || find_xdvdfs(f, base);
}

// The titles in an archive, in this order: the archive's own folder if it
// holds default.xbe (or its top-level game folders, when they hold
// everything); XDVDFS images, by name; game folders, shallowest first; in
// title listings, the other XBEs, outside game folders; the other images;
// then the same inside nested archives.
const launch_rule_t kLaunchRules[] = {
    {nullptr, FORMAT_CAP_VOLUME, 0, xdvdfs_disc},
    {"default.xbe", 0, LAUNCH_FOLDER},
    {"*.xbe", 0, LAUNCH_LOOSE},
    {nullptr, FORMAT_CAP_VOLUME, 0},
};

} // namespace

void register_formats() {
    FormatRegistry& r = FormatRegistry::instance();
    r.register_launch_rules(kLaunchRules, std::size(kLaunchRules));
}

} // namespace systems::xbox::media
