// vfs/launch.cpp — the titles in an archive, by the systems' launch rules
// (format_registry.hpp's launch_rule_t; vfs.hpp's find_launch_files).
#include "vfs/archive.hpp"
#include "vfs/format_registry.hpp"
#include "vfs/vfs.hpp"

#include <algorithm>

namespace vfs {

namespace {

std::string base_name(const std::string& rel) {
    const size_t s = rel.rfind('/');
    return s == std::string::npos ? rel : rel.substr(s + 1);
}

std::string dir_name(const std::string& rel) {
    const size_t s = rel.rfind('/');
    return s == std::string::npos ? std::string() : rel.substr(0, s);
}

bool inside(const std::string& rel, const std::string& folder) {
    return folder.empty() || (rel.size() > folder.size() && rel.compare(0, folder.size(), folder) == 0 && rel[folder.size()] == '/');
}

// A rule's name and capabilities (not its probe) take the file `rel`.
bool names(const launch_rule_t& r, const std::string& rel) {
    if (r.name) {
        const std::string_view n = r.name;
        if (n.size() > 1 && n[0] == '*' ? extension(rel) != n.substr(1) : !detail::iequals(base_name(rel), n)) return false;
    }
    return !r.capabilities || extension_has(extension(rel), r.capabilities);
}

// The folder titles the listing `tree` of `root` alone shows, to `out`:
// false when finding the titles takes more (a probe, nested archives).
bool listed_folder_titles(const std::string& root, const std::vector<TreeEntry>& tree, std::vector<std::string>& out) {
    const std::vector<launch_rule_t>& rules = FormatRegistry::instance().launch_rules();
    auto folder_file = [&](const TreeEntry& t) {
        if (t.dir) return false;
        for (const launch_rule_t& r : rules)
            if ((r.flags & LAUNCH_FOLDER) && names(r, t.rel)) return true;
        return false;
    };
    // A folder title at the root: the whole archive is the title.
    for (const TreeEntry& t : tree)
        if (folder_file(t) && t.rel.find('/') == std::string::npos) { out.push_back(root); return true; }
    // Folder titles at the top ("Game/default.xbe", what a hard-disk ready
    // archive holds) that hold everything in the archive: those are its
    // titles, as a kernel would launch them.  Nothing else is opened: a disc
    // image's header, or a nested archive, may lie behind gigabytes of a
    // solid stream.
    std::vector<std::string> top;
    for (const TreeEntry& t : tree)
        if (folder_file(t) && std::count(t.rel.begin(), t.rel.end(), '/') == 1) top.push_back(dir_name(t.rel));
    const bool all = !top.empty() && std::all_of(tree.begin(), tree.end(), [&](const TreeEntry& t) {
        return std::any_of(top.begin(), top.end(), [&](const std::string& f) { return inside(t.rel, f) || (t.dir && t.rel == f); });
    });
    if (!all) return false;
    std::sort(top.begin(), top.end());
    for (const std::string& f : top) out.push_back(join_path(root, f));
    return true;
}

void find_in(const std::string& archive, int depth, Access access, bool listing, std::vector<std::string>& out) {
    std::string err;
    const std::string root = is_archive_path(archive) ? archive : archive + std::string(ARCHIVE_DELIMITER);
    const std::vector<TreeEntry> tree = archive_tree(root, err, access);
    if (tree.empty()) return;
    const std::vector<launch_rule_t>& rules = FormatRegistry::instance().launch_rules();
    if (listed_folder_titles(root, tree, out)) return;
    // Each file goes to the first rule that takes it (the probe opens it).
    // A later part of a split image beside its part 1 is no title: part 1 is.
    auto continues = [&](const std::string& rel) {
        const std::string first = split_first_part(rel);
        return !first.empty() && std::any_of(tree.begin(), tree.end(), [&](const TreeEntry& o) { return o.rel == first; });
    };
    std::vector<size_t> rule_of(tree.size(), rules.size());
    for (size_t i = 0; i < tree.size(); ++i) {
        const TreeEntry& t = tree[i];
        if (t.dir || continues(t.rel)) continue;
        FilePtr f;
        bool opened = false;
        for (size_t r = 0; r < rules.size() && rule_of[i] == rules.size(); ++r) {
            if (!names(rules[r], t.rel)) continue;
            if (rules[r].probe && !opened) { f = open(join_path(root, t.rel), err, Access::Scan); opened = true; }
            if (!rules[r].probe || (f && rules[r].probe(*f))) rule_of[i] = r;
        }
    }
    // The titles, rule by rule: folders shallowest first, none inside
    // another; files by name.
    std::vector<std::string> folders;
    for (size_t r = 0; r < rules.size(); ++r) {
        std::vector<std::string> found;
        for (size_t i = 0; i < tree.size(); ++i) {
            if (rule_of[i] != r) continue;
            const std::string& rel = tree[i].rel;
            if (rules[r].flags & LAUNCH_FOLDER) found.push_back(dir_name(rel));
            else if (!(rules[r].flags & LAUNCH_LOOSE) ||
                     (listing && std::none_of(folders.begin(), folders.end(), [&](const std::string& g) { return inside(rel, g); })))
                found.push_back(rel);
        }
        if (rules[r].flags & LAUNCH_FOLDER) {
            std::sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) {
                const auto da = std::count(a.begin(), a.end(), '/'), db = std::count(b.begin(), b.end(), '/');
                return da != db ? da < db : a < b;
            });
            for (const std::string& f : found) {
                if (std::any_of(folders.begin(), folders.end(), [&](const std::string& g) { return inside(f, g); })) continue;
                folders.push_back(f);
                out.push_back(join_path(root, f));
            }
            continue;
        }
        std::sort(found.begin(), found.end());
        for (const std::string& f : found) out.push_back(join_path(root, f));
    }
    if (depth <= 0) return;
    std::vector<std::string> nested;
    for (const TreeEntry& t : tree)
        if (!t.dir && is_archive_extension(extension(t.rel))) nested.push_back(join_path(root, t.rel));
    std::sort(nested.begin(), nested.end());
    for (const std::string& n : nested) find_in(n, depth - 1, access, listing, out);
}

} // namespace

std::string listed_title(const std::string& folder, Access access, bool& probes) {
    probes = false;
    std::string err;
    const std::vector<TreeEntry> tree = archive_tree(folder, err, access);
    std::vector<std::string> out;
    if (tree.empty() || listed_folder_titles(folder, tree, out)) return out.empty() ? std::string() : out[0];
    const std::vector<launch_rule_t>& rules = FormatRegistry::instance().launch_rules();
    for (const TreeEntry& t : tree) {
        if (t.dir) continue;
        if (is_archive_extension(extension(t.rel))) { probes = true; break; }
        for (const launch_rule_t& r : rules)
            if (!(r.flags & (LAUNCH_FOLDER | LAUNCH_LOOSE)) && names(r, t.rel)) { probes = true; break; }
        if (probes) break;
    }
    return std::string();
}

std::vector<std::string> find_launch_files(const std::string& archive, int max_depth, Access access, bool listing) {
    std::vector<std::string> out;
    find_in(archive, max_depth, access, listing, out);
    return out;
}

std::string launch_file(const std::string& title) {
    std::string name;   // the folder titles' file ("default.xbe")
    for (const launch_rule_t& r : FormatRegistry::instance().launch_rules()) {
        if (names(r, filename(title))) return title;
        if ((r.flags & LAUNCH_FOLDER) && name.empty() && r.name) name = r.name;
    }
    if (title.size() >= ARCHIVE_DELIMITER.size() &&
        title.compare(title.size() - ARCHIVE_DELIMITER.size(), ARCHIVE_DELIMITER.size(), ARCHIVE_DELIMITER) == 0)
        return title + name;
    std::string t = title;
    while (!t.empty() && t.back() == '/') t.pop_back();
    return t + '/' + name;
}

} // namespace vfs
