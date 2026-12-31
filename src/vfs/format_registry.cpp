// vfs/format_registry.cpp — the format registry and its queries
// (format_registry.hpp; after cermu's src/core/formats/format_registry.cpp).
#include "vfs/format_registry.hpp"
#include "vfs/archive.hpp"
#include "vfs/chd_image.hpp"
#include "vfs/qcow2_image.hpp"

#include <algorithm>
#include <cctype>

namespace vfs {

// The VFS's own formats, each registered next to its code.
void register_archive_formats(FormatRegistry& r);      // archive.cpp

FormatRegistry& FormatRegistry::instance() {
    static FormatRegistry r = [] {
        FormatRegistry reg;
        // A plain disc image, read as it is (a system finds its filesystem in it).
        static const char* const iso[] = {".iso", nullptr};
        static const format_descriptor_t plain = {"ISO", "Disc image (ISO), read as it is", iso,
                                                  FORMAT_CAP_VOLUME | FORMAT_CAP_SPLIT_PARTS};
        static const char* const chd[] = {".chd", nullptr};
        static const format_descriptor_t chd_image = {"CHD", "CHD image (compressed hunks of data)", chd, FORMAT_CAP_VOLUME | FORMAT_CAP_SLOW_READ,
                                                      identify_chd, open_chd};
        static const char* const qcow2[] = {".qcow2", nullptr};
        static const format_descriptor_t qcow2_image = {"qcow2", "QEMU disk image (qcow2)", qcow2, FORMAT_CAP_DISK,
                                                        identify_qcow2, open_qcow2};
        reg.register_format(&plain);
        reg.register_format(&chd_image);
        reg.register_format(&qcow2_image);
        register_archive_formats(reg);
        return reg;
    }();
    return r;
}

void FormatRegistry::register_format(const format_descriptor_t* d) {
    if (!d || std::find(formats_.begin(), formats_.end(), d) != formats_.end()) return;
    formats_.push_back(d);
    for (const char* const* e = d->extensions; e && *e; ++e)
        if (std::string_view(*e).find('.', 1) != std::string_view::npos) compound_.emplace_back(*e);
}

void FormatRegistry::register_launch_rules(const launch_rule_t* rules, size_t count) {
    if (std::find(launch_tables_.begin(), launch_tables_.end(), rules) != launch_tables_.end()) return;
    launch_tables_.push_back(rules);
    launch_rules_.insert(launch_rules_.end(), rules, rules + count);
}

const format_descriptor_t* FormatRegistry::find_by_extension(std::string_view ext) const {
    if (ext.empty()) return nullptr;
    for (const format_descriptor_t* f : formats_)
        for (const char* const* e = f->extensions; e && *e; ++e)
            if (format_ext_match(ext, *e)) return f;
    return nullptr;
}

const format_descriptor_t* FormatRegistry::identify(const uint8_t* head, size_t head_size, uint64_t file_size,
                                                    const char* ext) const {
    float best = 0.0f;
    const format_descriptor_t* found = nullptr;
    for (const format_descriptor_t* f : formats_) {
        if (!f->identify) continue;
        const float c = f->identify(head, head_size, file_size, ext);
        if (c > best) { best = c; found = f; }
    }
    return found;
}

std::vector<std::string> FormatRegistry::get_all_extensions(uint32_t caps) const {
    std::vector<std::string> out;
    for (const format_descriptor_t* f : formats_)
        if (f->capabilities & caps)
            for (const char* const* e = f->extensions; e && *e; ++e) out.emplace_back(*e);
    return out;
}

std::string FormatRegistry::get_file_dialog_filter(uint32_t caps) const {
    std::string out;
    for (const std::string& e : get_all_extensions(caps)) out += (out.empty() ? "" : ",") + e;
    return out;
}

bool format_ext_match(std::string_view ext, std::string_view target) { return detail::iequals(ext, target); }

bool extension_has(std::string_view ext, uint32_t caps) {
    const format_descriptor_t* f = FormatRegistry::instance().find_by_extension(ext);
    return f && (f->capabilities & caps);
}

FilePtr open_image(FilePtr file, const PartOpener& parts, std::string& err, bool* wrapped) {
    if (wrapped) *wrapped = false;
    if (!file) { err = "no file"; return nullptr; }
    uint8_t head[FormatRegistry::HEAD_BYTES] = {};
    const size_t n = file->read(0, head, sizeof head);
    const format_descriptor_t* f = FormatRegistry::instance().identify(head, n, file->size(), nullptr);
    if (!f || !f->open) {
        std::vector<FilePtr> all{std::move(file)};
        for (FilePtr p; parts && (p = parts(int(all.size()) + 1));) all.push_back(std::move(p));
        return all.size() == 1 ? all[0] : std::make_shared<ConcatFile>(std::move(all));
    }
    if (wrapped) *wrapped = true;
    return f->open(std::move(file), parts, err);
}

bool split_part_name(std::string_view path, std::string& stem, int& part, std::string& ext) {
    const size_t dot = path.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return false;
    if (!extension_has(path.substr(dot), FORMAT_CAP_SPLIT_PARTS)) return false;
    size_t d = dot;
    while (d > 0 && std::isdigit((unsigned char)path[d - 1])) --d;
    if (d == dot || dot - d > 2 || d == 0 || path[d - 1] != '.') return false;
    part = std::stoi(std::string(path.substr(d, dot - d)));
    if (part < 1) return false;
    stem = std::string(path.substr(0, d - 1));
    ext = std::string(path.substr(dot));
    return true;
}

std::string split_first_part(std::string_view path) {
    std::string stem, ext;
    int part = 0;
    return split_part_name(path, stem, part, ext) && part > 1 ? stem + ".1" + ext : std::string();
}

} // namespace vfs
