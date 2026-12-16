// boot_files.cpp — see boot_files.hpp.
#include "frontend/boot_files.hpp"
#include "frontend/paths.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace frontend {
namespace fs = std::filesystem;

const char* boot_role_name(int role) {
    static const char* names[kBootRoles] = { "BIOS image", "MCPX 1.0 boot ROM", "MCPX 1.0 2BL key" };
    return role >= 0 && role < kBootRoles ? names[role] : "";
}
const char* boot_role_file(int role) {
    static const char* names[kBootRoles] = { "bios.bin", "mcpx_1.0.bin", "rc4_key.bin" };
    return role >= 0 && role < kBootRoles ? names[role] : "";
}

bool boot_file_size_ok(uint64_t size) {
    return size == 16 || size == 512 || size == 256u << 10 || size == 512u << 10 || size == 1u << 20;
}

const KnownImage* identify_boot_file(const std::string& path, const KnownImage* table, size_t n) {
    std::error_code ec;
    const fs::path p = path_from_utf8(path);
    if (!fs::is_regular_file(p, ec)) return nullptr;
    const uint64_t size = fs::file_size(p, ec);
    if (ec || !boot_file_size_ok(size)) return nullptr;
    std::ifstream f(p, std::ios::binary);
    std::vector<uint8_t> d(size);
    if (!f.read(reinterpret_cast<char*>(d.data()), std::streamsize(size))) return nullptr;
    return systems::xbox::known_image(d.data(), d.size(), table, n);
}

int boot_kind_role(KnownKind kind, bool* supported) {
    bool ok = true;
    int role = -1;
    switch (kind) {
    case KnownKind::bios:        role = kBootBios; break;
    case KnownKind::bios_mcpx11: role = kBootBios; ok = false; break;
    case KnownKind::mcpx10_rom:  role = kBootMcpxRom; break;
    case KnownKind::mcpx11_rom:  role = kBootMcpxRom; ok = false; break;
    case KnownKind::key_mcpx10:  role = kBootKey; break;
    case KnownKind::key_mcpx11:  role = kBootKey; ok = false; break;
    case KnownKind::other:       break;
    }
    if (supported) *supported = ok;
    return role;
}

BootNeeds boot_needs(const std::string& bios, const std::string& mcpx, const std::string& key,
                     const KnownImage* table, size_t n) {
    BootNeeds need;
    std::error_code ec;
    auto readable = [&](const std::string& p) { return !p.empty() && fs::is_regular_file(path_from_utf8(p), ec); };
    auto kind_of = [&](const std::string& p) {
        const KnownImage* k = p.empty() ? nullptr : identify_boot_file(p, table, n);
        return k ? k->kind : KnownKind::other;
    };
    const KnownKind b = kind_of(bios), m = kind_of(mcpx), k = kind_of(key);
    for (KnownKind x : { b, m, k }) {
        bool supported = true;
        if (boot_kind_role(x, &supported) >= 0 && !supported) {
            need.unsupported = x == KnownKind::bios_mcpx11 ? "a BIOS for MCPX 1.1 consoles (4817 and later)"
                             : x == KnownKind::mcpx11_rom  ? "the MCPX 1.1 boot ROM"
                                                           : "the MCPX 1.1-era (4817+) boot key";
            break;
        }
    }
    need.bios = !readable(bios) || b == KnownKind::bios_mcpx11;
    need.rom_or_key = b == KnownKind::bios && m != KnownKind::mcpx10_rom && k != KnownKind::key_mcpx10;
    return need;
}

// ---- The search ----

// Default folders.  Verified: read from the project's source or docs; the
// others are the usual defaults, not checked yet.
const EmulatorFolder EMULATOR_FOLDERS[] = {
    // xemu: SDL_GetPrefPath("xemu", "xemu") + xemu.toml, [sys.files]
    // bootrom_path / flashrom_path (xemu's ui/xemu-settings.cc, config_spec.yml).
    { "xemu",           kOsLinux,   kBaseData,    "xemu/xemu/xemu.toml", "bootrom_path,flashrom_path", true },
    { "xemu",           kOsWindows, kBaseAppData, "xemu/xemu/xemu.toml", "bootrom_path,flashrom_path", true },
    { "xemu",           kOsMac,     kBaseData,    "xemu/xemu/xemu.toml", "bootrom_path,flashrom_path", true },
    { "xemu",           kOsAll,     kBaseData,    "xemu/xemu", nullptr, true },
    { "xemu",           kOsWindows, kBaseAppData, "xemu/xemu", nullptr, true },
    { "xemu (Flatpak)", kOsLinux,   kBaseHome,    ".var/app/app.xemu.xemu/data/xemu/xemu/xemu.toml", "bootrom_path,flashrom_path", false },
    // Cxbx-Reloaded: %APPDATA%/Cxbx-Reloaded (its src/common/Settings.cpp).
    { "Cxbx-Reloaded",  kOsWindows, kBaseAppData, "Cxbx-Reloaded", nullptr, true },
    { "Cxbx",           kOsWindows, kBaseAppData, "Cxbx", nullptr, false },
    { "XQEMU",          kOsLinux,   kBaseData,    "xqemu", nullptr, false },
    { "XQEMU",          kOsWindows, kBaseAppData, "xqemu", nullptr, false },
    { "hakuX",          kOsWindows, kBaseAppData, "hakuX", nullptr, false },
    { "xbased",         kOsWindows, kBaseAppData, "xbased", nullptr, false },
    // RetroArch: retroarch.cfg system_directory, else the default system folder.
    { "RetroArch",      kOsLinux,   kBaseConfig,  "retroarch/retroarch.cfg", "system_directory", false },
    { "RetroArch",      kOsLinux,   kBaseConfig,  "retroarch/system", nullptr, false },
    { "RetroArch",      kOsWindows, kBaseAppData, "RetroArch/retroarch.cfg", "system_directory", false },
    { "RetroArch",      kOsWindows, kBaseAppData, "RetroArch/system", nullptr, false },
    { "RetroArch",      kOsMac,     kBaseData,    "RetroArch/config/retroarch.cfg", "system_directory", false },
    { "RetroArch",      kOsMac,     kBaseData,    "RetroArch/system", nullptr, false },
    { "EmuDeck",        kOsAll,     kBaseHome,    "Emulation/bios", nullptr, false },   // and its xemu subfolder
    { "RetroDECK",      kOsLinux,   kBaseHome,    "retrodeck/bios", nullptr, false },
    { "Batocera",       kOsLinux,   kBaseAbsolute, "/userdata/bios", nullptr, false },
    { "Recalbox",       kOsLinux,   kBaseAbsolute, "/recalbox/share/bios", nullptr, false },
    { "RetroBat",       kOsWindows, kBaseAbsolute, "C:/RetroBat/bios", nullptr, false },
    { "LaunchBox",      kOsWindows, kBaseHome,    "LaunchBox/Emulators", nullptr, false },
    { "ES-DE",          kOsAll,     kBaseHome,    "ES-DE", nullptr, false },
};
const size_t EMULATOR_FOLDER_COUNT = sizeof EMULATOR_FOLDERS / sizeof EMULATOR_FOLDERS[0];

HostFolders host_folders(const std::function<const char*(const char*)>& getenv) {
    auto env = [&](const char* name) { const char* v = getenv(name); return std::string(v ? v : ""); };
    HostFolders h;
#ifdef _WIN32
    h.home    = env("USERPROFILE");
    h.appdata = env("APPDATA");
    h.data    = env("LOCALAPPDATA");
    h.config  = h.appdata;
    // Known Folders' defaults (a moved Downloads folder is not followed).
    for (const char* d : { "Downloads", "Documents", "Desktop" })
        if (!h.home.empty()) h.user.push_back(h.home + "/" + d);
#else
    h.home = env("HOME");
#ifdef __APPLE__
    if (!h.home.empty()) h.data = h.config = h.home + "/Library/Application Support";
    for (const char* d : { "Downloads", "Documents", "Desktop" })
        if (!h.home.empty()) h.user.push_back(h.home + "/" + d);
#else
    h.data   = env("XDG_DATA_HOME");
    h.config = env("XDG_CONFIG_HOME");
    if (h.data.empty() && !h.home.empty())   h.data = h.home + "/.local/share";
    if (h.config.empty() && !h.home.empty()) h.config = h.home + "/.config";
    // XDG user dirs (user-dirs.dirs), else their English defaults.
    std::string dl = env("XDG_DOWNLOAD_DIR"), doc = env("XDG_DOCUMENTS_DIR"), desk = env("XDG_DESKTOP_DIR");
    if (!h.config.empty()) {
        std::ifstream f(path_from_utf8(h.config + "/user-dirs.dirs"));
        std::string line;
        while (std::getline(f, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos || line[0] == '#') continue;
            std::string v = line.substr(eq + 1);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            if (v.rfind("$HOME", 0) == 0) v = h.home + v.substr(5);
            const std::string k = line.substr(0, eq);
            if (k == "XDG_DOWNLOAD_DIR" && dl.empty()) dl = v;
            if (k == "XDG_DOCUMENTS_DIR" && doc.empty()) doc = v;
            if (k == "XDG_DESKTOP_DIR" && desk.empty()) desk = v;
        }
    }
    if (!h.home.empty()) {
        if (dl.empty()) dl = h.home + "/Downloads";
        if (doc.empty()) doc = h.home + "/Documents";
        if (desk.empty()) desk = h.home + "/Desktop";
    }
    for (const std::string& d : { dl, doc, desk })
        if (!d.empty()) h.user.push_back(d);
#endif
#endif
    return h;
}

// The values of `keys` ("a,b") in a TOML / cfg file: key = "value" or
// 'value' lines, sections ignored.
static std::vector<std::string> config_values(const fs::path& file, const std::string& keys) {
    std::vector<std::string> out;
    std::ifstream f(file);
    std::string line;
    while (std::getline(f, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(0, 1);
        if (k.empty() || ("," + keys + ",").find("," + k + ",") == std::string::npos) continue;
        std::string v = line.substr(eq + 1);
        const size_t q = v.find_first_of("\"'");
        if (q == std::string::npos) continue;
        const size_t e = v.find(v[q], q + 1);
        if (e == std::string::npos) continue;
        v = v.substr(q + 1, e - q - 1);
        if (!v.empty()) out.push_back(v);
    }
    return out;
}

SearchPlan search_plan(const std::string& bios_dir, const HostFolders& host, uint8_t os) {
    SearchPlan plan;
    std::error_code ec;
    auto add_dir = [&](const std::string& d) {
        if (d.empty() || !fs::is_directory(path_from_utf8(d), ec)) return;
        for (const std::string& x : plan.dirs) if (x == d) return;
        plan.dirs.push_back(d);
    };
    add_dir(bios_dir);
    for (const std::string& d : host.user) add_dir(d);
    for (size_t i = 0; i < EMULATOR_FOLDER_COUNT; ++i) {
        const EmulatorFolder& e = EMULATOR_FOLDERS[i];
        if (!(e.os & os)) continue;
        const std::string base = e.base == kBaseHome ? host.home : e.base == kBaseData ? host.data
                               : e.base == kBaseConfig ? host.config : e.base == kBaseAppData ? host.appdata : "";
        if (e.base != kBaseAbsolute && base.empty()) continue;
        const std::string p = e.base == kBaseAbsolute ? e.path : base + "/" + e.path;
        if (!e.config_keys) { add_dir(p); continue; }
        if (!fs::is_regular_file(path_from_utf8(p), ec)) continue;
        for (const std::string& v : config_values(path_from_utf8(p), e.config_keys)) {
            if (fs::is_directory(path_from_utf8(v), ec)) add_dir(v);
            else if (fs::is_regular_file(path_from_utf8(v), ec)) plan.files.push_back(v);
        }
    }
    return plan;
}

SearchResult search_boot_files(const SearchPlan& plan, const bool want[kBootRoles], const SearchLimits& limits,
                               const KnownImage* table, size_t n, const std::function<bool()>& stop) {
    SearchResult r;
    bool wanted[kBootRoles];
    for (int i = 0; i < kBootRoles; ++i) wanted[i] = want[i];
    auto open_roles = [&] { for (bool w : wanted) if (w) return true; return false; };
    const auto t0 = std::chrono::steady_clock::now();
    auto out_of_budget = [&] {
        if (r.files_seen >= limits.max_files ||
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > limits.max_seconds ||
            (stop && stop())) { r.cut_short = true; return true; }
        return false;
    };
    auto consider = [&](const fs::path& p) {
        const KnownImage* k = identify_boot_file(path_to_utf8(p), table, n);
        if (!k) return;
        bool supported = true;
        const int role = boot_kind_role(k->kind, &supported);
        if (role < 0 || !supported || !wanted[role]) return;
        r.found[role] = BootFile{ path_to_utf8(p), k->name, k->kind };
        wanted[role] = false;
    };
    for (const std::string& f : plan.files) {
        if (!open_roles() || out_of_budget()) return r;
        ++r.files_seen;
        consider(path_from_utf8(f));
    }
    // Breadth-first per root, so near files are found before deep ones.
    for (const std::string& root : plan.dirs) {
        std::vector<std::pair<fs::path, int>> queue{ { path_from_utf8(root), 0 } };
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            if (!open_roles() || out_of_budget()) return r;
            const auto [dir, depth] = queue[qi];
            std::error_code ec;
            // A folder with too many entries is a huge tree: skipped whole.
            std::vector<fs::directory_entry> entries;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                entries.push_back(*it);
                if (entries.size() > limits.max_dir_entries) break;
            }
            if (entries.size() > limits.max_dir_entries) continue;
            for (const fs::directory_entry& e : entries) {
                if (!open_roles() || out_of_budget()) return r;
                ++r.files_seen;
                const std::string name = path_to_utf8(e.path().filename());
                if (name.empty() || name[0] == '.') continue;            // hidden
                const fs::file_status st = e.symlink_status(ec);
                if (ec || fs::is_symlink(st)) continue;                    // links: not followed
                if (fs::is_directory(st)) {
                    if (depth + 1 <= limits.max_depth) queue.push_back({ e.path(), depth + 1 });
                } else if (fs::is_regular_file(st) && boot_file_size_ok(e.file_size(ec)) && !ec) {
                    consider(e.path());
                }
            }
        }
    }
    return r;
}

bool adopt_boot_file(const std::string& src, const std::string& bios_dir, int role, std::string& err) {
    std::error_code ec;
    const fs::path dir = path_from_utf8(bios_dir);
    fs::create_directories(dir, ec);
    const fs::path dst = dir / boot_role_file(role);
    if (fs::equivalent(path_from_utf8(src), dst, ec)) return true;
    fs::copy_file(path_from_utf8(src), dst, fs::copy_options::overwrite_existing, ec);
    if (ec) { err = "cannot copy " + src + ": " + ec.message(); return false; }
    return true;
}

} // namespace frontend
