// vfs/formats.cpp — the format table and its queries (formats.hpp).
#include "vfs/formats.hpp"
#include "vfs/vfs.hpp"

#include <cctype>

namespace vfs {

// The descriptors, each next to its code.
const Format& cci_format();          // compressed_image.cpp
const Format& cso_format();          // compressed_image.cpp
const std::vector<const Format*>& libarchive_formats();   // archive.cpp

namespace {

// A plain disc image: an XISO, a full dump (XDVDFS after the video
// partition) or any other ISO, read as it is (disc.cpp finds the XDVDFS).
const Format& plain_image_format() {
    static const Format f = [] {
        Format x{"ISO", "Disc image (XISO, full dump or ISO)", FormatKind::Image, {".iso", ".xiso"}};
        return x;
    }();
    return f;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = char(std::tolower((unsigned char)c));
    return out;
}

} // namespace

const std::vector<const Format*>& formats() {
    static const std::vector<const Format*> table = [] {
        // Images first, then archives; within each, the order the extension
        // lists and file-dialog patterns show.
        std::vector<const Format*> t = {&plain_image_format(), &cci_format(), &cso_format()};
        for (const Format* f : libarchive_formats()) t.push_back(f);
        return t;
    }();
    return table;
}

const Format* format_for_extension(std::string_view ext_in) {
    const std::string ext = lower(ext_in);
    for (const Format* f : formats())
        for (const std::string& e : f->extensions)
            if (e == ext) return f;
    return nullptr;
}

const Format* image_wrapper_for(const uint8_t* head, size_t n) {
    for (const Format* f : formats())
        if (f->kind == FormatKind::Image && f->probe && f->probe(head, n)) return f;
    return nullptr;
}

FilePtr open_image(FilePtr file, const PartOpener& parts, std::string& err, bool* wrapped) {
    if (wrapped) *wrapped = false;
    if (!file) { err = "no file"; return nullptr; }
    uint8_t head[64] = {};
    const size_t n = file->read(0, head, sizeof head);
    const Format* f = image_wrapper_for(head, n);
    if (!f) return file;
    if (wrapped) *wrapped = true;
    return f->open(std::move(file), parts, err);
}

const std::vector<std::string>& compound_extensions() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out;
        for (const Format* f : formats())
            for (const std::string& e : f->extensions)
                if (e.find('.', 1) != std::string::npos) out.push_back(e);
        return out;
    }();
    return v;
}

bool split_part_name(std::string_view path, std::string& stem, int& part, std::string& ext) {
    const size_t dot = path.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return false;
    const Format* f = format_for_extension(path.substr(dot));
    if (!f || !f->split_parts) return false;
    size_t d = dot;
    while (d > 0 && std::isdigit((unsigned char)path[d - 1])) --d;
    if (d == dot || dot - d > 2 || d == 0 || path[d - 1] != '.') return false;
    part = std::stoi(std::string(path.substr(d, dot - d)));
    if (part < 1) return false;
    stem = std::string(path.substr(0, d - 1));
    ext = std::string(path.substr(dot));
    return true;
}

} // namespace vfs
