// media/formats.cpp — the Xbox formats and launch rules, registered with
// the VFS's format registry (vfs/format_registry.hpp).
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/compressed_image.hpp"

#include <cstring>
#include <iterator>

namespace systems::inline microsoft::xbox::media {

using namespace vfs;

namespace {

float identify_xbe(const uint8_t* head, size_t n, uint64_t, const char* ext) {
    if (n >= 4 && std::memcmp(head, "XBEH", 4) == 0) return 1.0f;
    return ext && format_ext_match(ext, ".xbe") ? 0.5f : 0.0f;
}

const char* const kXbeExt[] = {".xbe", nullptr};
const char* const kXisoExt[] = {".xiso", nullptr};
const char* const kCciExt[] = {".cci", nullptr};
const char* const kCsoExt[] = {".cso", nullptr};
constexpr uint32_t kWrapper = FORMAT_CAP_VOLUME | FORMAT_CAP_SPLIT_PARTS;

// In this order after the VFS's own (".iso" first): the file dialogs list
// the disc images as .iso, .xiso, .cci, .cso.
const format_descriptor_t kXiso = {"XISO", "XDVDFS image (an Xbox game partition alone)", kXisoExt, kWrapper};
const format_descriptor_t kCci = {"CCI", "Compressed Xbox disc image (CCI, LZ4)", kCciExt, kWrapper, identify_cci, open_cci};
const format_descriptor_t kCso = {"CSO", "Compressed Xbox disc image (CSO, LZ4)", kCsoExt, kWrapper, identify_cso, open_cso};
const format_descriptor_t kXbe = {"XBE", "Xbox executable", kXbeExt, FORMAT_CAP_LOADABLE, identify_xbe};

// An XDVDFS disc: CCI or CSO (Xbox formats, whatever they hold, listed
// without decoding), or an XDVDFS volume in one of the disc layouts, in
// the image as it is or in the one another wrapper (CHD) holds.
bool xdvdfs_disc(const File& f) {
    uint8_t head[FormatRegistry::HEAD_BYTES] = {};
    const size_t n = f.read(0, head, sizeof head);
    const format_descriptor_t* wrapper = FormatRegistry::instance().identify(head, n, f.size(), nullptr);
    if (wrapper == &kCci || wrapper == &kCso) return true;
    uint64_t base;
    if (!wrapper || !wrapper->open) return find_xdvdfs(f, base);
    std::string err;
    const FilePtr plain = wrapper->open(FilePtr(&f, [](const File*) {}), nullptr, err);
    return plain && find_xdvdfs(*plain, base);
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
    for (const format_descriptor_t* f : {&kXiso, &kCci, &kCso, &kXbe}) r.register_format(f);
    r.register_launch_rules(kLaunchRules, std::size(kLaunchRules));
}

} // namespace systems::xbox::media
