// library.cpp — title library scan and search (see library.hpp).
#include "frontend/library.hpp"
#include "frontend/paths.hpp"
#include "xbox/hle/ucs2.hpp"
#include "xbox/hle/xiso.hpp"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>

namespace frontend {

namespace fs = std::filesystem;

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

bool has_xbe_ext(const fs::path& p) { return lowered(path_to_utf8(p.extension())) == ".xbe"; }
bool has_xiso_ext(const fs::path& p) {
    const std::string e = lowered(path_to_utf8(p.extension()));
    return e == ".iso" || e == ".xiso";
}

void scan_dir(const fs::path& dir, int depth, int max_depth, std::vector<fs::path>& out) {
    std::error_code ec;
    std::vector<fs::path> xbes, isos, subdirs;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& e = *it;
        std::error_code ec2;
        const std::string name = path_to_utf8(e.path().filename());
        if (name.empty() || name[0] == '.') continue;
        if (e.is_directory(ec2)) subdirs.push_back(e.path());
        else if (e.is_regular_file(ec2) && has_xbe_ext(e.path())) xbes.push_back(e.path());
        else if (e.is_regular_file(ec2) && has_xiso_ext(e.path()) && xbe::XisoImage::is_xiso(path_to_utf8(e.path())))
            isos.push_back(e.path());
    }
    for (const fs::path& x : xbes)
        if (lowered(path_to_utf8(x.filename())) == "default.xbe") { out.push_back(x); return; }
    out.insert(out.end(), xbes.begin(), xbes.end());
    out.insert(out.end(), isos.begin(), isos.end());
    if (depth >= max_depth) return;
    std::sort(subdirs.begin(), subdirs.end());
    for (const fs::path& d : subdirs) scan_dir(d, depth + 1, max_depth, out);
}

} // namespace

TitleEntry make_entry(const std::string& xbe_path) {
    TitleEntry e;
    e.path = xbe_path;
    const fs::path p = path_from_utf8(xbe_path);
    e.folder = path_to_utf8(p.parent_path().filename());

    // An XISO stands for its default.xbe, read from the image.
    std::ifstream f;
    xbe::XisoImage iso;
    xbe::XisoImage::Entry iso_xbe;
    const bool is_iso = has_xiso_ext(p);
    if (is_iso) {
        std::string err;
        if (!iso.open(xbe_path, err) || !iso.lookup("default.xbe", iso_xbe) || iso_xbe.dir) iso_xbe = {};
    } else {
        f.open(p, std::ios::binary);
    }
    auto read_at = [&](uint64_t off, void* buf, size_t len) {
        if (is_iso) return iso_xbe.size && iso.read(iso_xbe, off, buf, len) == len;
        f.clear();
        f.seekg(std::streamoff(off));
        return bool(f && f.read(reinterpret_cast<char*>(buf), std::streamsize(len)));
    };

    // XBE image header: magic "XBEH" at 0, base address at 0x104,
    // certificate address at 0x118; certificate: title ID at 8, the
    // UCS-2 title (40 characters) at 0x0C (xbe_loader.hpp).
    uint8_t hdr[0x11C] = {};
    auto rd32 = [](const uint8_t* b) { uint32_t v; memcpy(&v, b, 4); return v; };
    if (read_at(0, hdr, sizeof hdr) && rd32(hdr) == 0x48454258u) {
        e.valid = true;
        const uint32_t base = rd32(hdr + 0x104), cert_va = rd32(hdr + 0x118);
        uint8_t cert[0x0C + 80] = {};
        if (cert_va > base && read_at(cert_va - base, cert, sizeof cert)) {
            e.title_id = rd32(cert + 8);
            uint16_t name[40];
            memcpy(name, cert + 0x0C, sizeof name);
            e.title = xbe::ucs2_to_utf8(name, 40);
            while (!e.title.empty() && e.title.back() == ' ') e.title.pop_back();
        }
    }
    if (e.title.empty()) {
        // default.xbe: the folder says more; otherwise the file name.
        const std::string stem = path_to_utf8(p.stem());
        e.title = lowered(stem) == "default" && !e.folder.empty() ? e.folder : stem;
    }
    return e;
}

bool title_less(const TitleEntry& a, const TitleEntry& b) {
    const std::string la = lowered(a.title), lb = lowered(b.title);
    if (la != lb) return la < lb;
    return a.path < b.path;
}

std::vector<TitleEntry> scan_library(const std::vector<std::string>& dirs, int max_depth) {
    std::vector<fs::path> found;
    for (const std::string& d : dirs) {
        std::error_code ec;
        const fs::path root = path_from_utf8(d);
        if (!fs::is_directory(root, ec)) continue;
        scan_dir(root, 0, max_depth, found);
    }
    std::set<std::string> seen;
    std::vector<TitleEntry> out;
    for (const fs::path& p : found) {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(p, ec);
        const std::string key = path_to_utf8(ec ? p.lexically_normal() : canon);
        if (!seen.insert(key).second) continue;
        out.push_back(make_entry(path_to_utf8(p.lexically_normal())));
    }
    std::sort(out.begin(), out.end(), title_less);
    return out;
}

bool title_matches(const TitleEntry& e, std::string_view query) {
    char id[16];
    snprintf(id, sizeof id, "%08x", unsigned(e.title_id));
    const std::string hay = lowered(e.title) + '\n' + lowered(e.path) + '\n' + id;
    size_t p = 0;
    while (p < query.size()) {
        while (p < query.size() && (query[p] == ' ' || query[p] == '\t')) ++p;
        size_t q = p;
        while (q < query.size() && query[q] != ' ' && query[q] != '\t') ++q;
        if (q > p && hay.find(lowered(query.substr(p, q - p))) == std::string::npos) return false;
        p = q;
    }
    return true;
}

std::vector<int> filter_titles(const std::vector<TitleEntry>& entries, std::string_view query) {
    std::vector<int> out;
    for (size_t i = 0; i < entries.size(); ++i)
        if (title_matches(entries[i], query)) out.push_back(int(i));
    return out;
}

} // namespace frontend
