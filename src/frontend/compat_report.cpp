// compat_report.cpp — compatibility reports and their targets (compat_report.hpp).
#include "frontend/compat_report.hpp"
#include "frontend/fetch.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/utsname.h>
#endif
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#define XERMU_REPORT_CPUID 1
#endif

namespace frontend::report {

std::vector<std::pair<std::string, std::string>> report_fields(const CompatReport& r) {
    std::vector<std::pair<std::string, std::string>> f;
    auto add = [&](const char* k, const std::string& v) { if (!v.empty()) f.emplace_back(k, v); };
    add("Title", r.title);
    add("Title ID", r.title_id);
    add("Region", r.region);
    add("XDK build", r.xdk);
    add("Disc", r.disc);
    add("Xermu", r.xermu_version);
    add("Kernel", r.kernel);
    add("Renderer", r.renderer);
    add("Render scale", std::to_string(r.render_scale) + "x");
    add("OS", r.os_version.empty() ? r.os : r.os + " " + r.os_version);
    add("CPU", r.cpu);
    add("GPU", r.gpu);
    add("Driver", r.driver);
    if (r.ram_mb > 0) add("RAM", std::to_string((r.ram_mb + 512) / 1024) + " GB");
    if (!r.screenshot.empty()) add("Screenshot", "attached separately");
    return f;
}

std::string report_text(const CompatReport& r, const char* rating_label, bool markdown) {
    std::string o = markdown ? "**" + r.title + "**: " + rating_label + "\n\n" : r.title + ": " + rating_label + "\n\n";
    if (!r.notes.empty()) o += r.notes + "\n\n";
    for (const auto& [k, v] : report_fields(r)) o += (markdown ? "- " + k + ": " : k + ": ") + v + "\n";
    return o;
}

std::string disc_kind(const std::string& path) {
    const size_t dot = path.rfind('.');
    std::string ext = dot == std::string::npos ? std::string() : path.substr(dot + 1);
    for (char& c : ext) c = char(std::tolower((unsigned char)c));
    std::string k = ext == "xbe" ? "XBE folder" : ext == "iso" || ext == "xiso" ? "XISO" : ext == "cci" ? "CCI"
                    : ext == "cso" ? "CSO" : "";
    if (path.find("!/") != std::string::npos) k = k.empty() ? "archive" : k + " in an archive";
    return k;
}

std::string json_quote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o + "\"";
}

const char* emuready_os(const std::string& os) {
    if (os == "Windows") return "WINDOWS";
    if (os == "Linux") return "LINUX";
    if (os == "macOS") return "MACOS";
    if (os == "FreeBSD") return "FREEBSD";
    return "OTHER";
}

std::string emuready_notes(const CompatReport& r) {
    std::string o = r.notes;
    if (!o.empty()) o += "\n\n";
    o += "Reported from Xermu.";
    for (const auto& [k, v] : report_fields(r))
        if (k != "Title" && k != "CPU" && k != "GPU" && k != "RAM") o += "\n" + k + ": " + v;
    return o.size() > 5000 ? o.substr(0, 5000) : o;   // the API's limit
}

std::string emuready_create_body(const CompatReport& r, const EmuReadyIds& ids) {
    std::string j = "{\"json\":{\n  \"gameId\":" + json_quote(ids.game_id);
    j += ",\n  \"emulatorId\":" + json_quote(ids.emulator_id);
    j += ",\n  \"performanceId\":" + std::to_string(ids.performance_id);
    j += ",\n  \"cpuId\":" + json_quote(ids.cpu_id);
    if (!ids.gpu_id.empty()) j += ",\n  \"gpuId\":" + json_quote(ids.gpu_id);
    j += ",\n  \"memorySize\":" + std::to_string(std::clamp((r.ram_mb + 512) / 1024, 1, 256));
    j += ",\n  \"os\":" + json_quote(emuready_os(r.os));
    j += ",\n  \"osVersion\":" + json_quote(r.os_version.empty() ? r.os : r.os_version);
    j += ",\n  \"notes\":" + json_quote(emuready_notes(r));
    return j + "\n}}";
}

int emuready_performance_id(const std::vector<Item>& scales, int rating) {
    if (rating < 0 || rating >= kRatings) return 0;
    for (const Item& s : scales) {
        std::string a = s.name, b = kTargets[0].levels[rating];
        for (char& c : a) c = char(std::tolower((unsigned char)c));
        for (char& c : b) c = char(std::tolower((unsigned char)c));
        if (a == b) return std::atoi(s.id.c_str());
    }
    return 0;
}

namespace {
// Follows `keys` through nested objects; `at` reads the value found.
template <class F> bool json_at(fetch::Json& j, const std::vector<std::string>& keys, size_t k, F&& at) {
    if (k == keys.size()) return at();
    if (!j.lit('{') || j.lit('}')) return false;
    std::string key;
    do {
        if (!j.str(key) || !j.lit(':')) return false;
        if (key == keys[k]) return json_at(j, keys, k + 1, at);
        if (!j.value()) return false;
    } while (j.lit(','));
    return false;
}

bool read_item(fetch::Json& j, Item& it) {
    return j.object([&](const std::string& key) {
        if (key == "id") return j.value(&it.id);
        if (key == "title" || key == "label" || key == "modelName" || key == "name") {
            std::string t;
            if (!j.value(&t)) return false;
            if (it.name.empty() || key != "name") it.name = t;   // the specific field wins over "name"
            return true;
        }
        if (key == "rank") {
            std::string t;
            if (!j.value(&t)) return false;
            it.rank = std::atoi(t.c_str());
            return true;
        }
        if (key == "brand" || key == "system") {
            j.ws();
            if (j.i < j.s.size() && j.s[j.i] == '{')
                return j.object([&](const std::string& k2) { return k2 == "name" ? j.value(&it.group) : j.value(); });
        }
        return j.value();
    });
}
} // namespace

bool parse_items(const std::string& body, const std::string& list, std::vector<Item>& out) {
    out.clear();
    fetch::Json j{body};
    std::vector<std::string> keys = {"result", "data", "json"};
    if (!list.empty()) keys.push_back(list);
    return json_at(j, keys, 0, [&] {
        return j.array([&] {
            Item it;
            if (!read_item(j, it)) return false;
            out.push_back(std::move(it));
            return true;
        });
    });
}

bool parse_created(const std::string& body, std::string& id_or_error) {
    id_or_error.clear();
    {
        fetch::Json j{body};
        Item it;
        if (json_at(j, {"result", "data", "json"}, 0, [&] { return read_item(j, it); }) && !it.id.empty()) {
            id_or_error = it.id;
            return true;
        }
    }
    fetch::Json j{body};
    std::string msg;
    json_at(j, {"error", "json"}, 0, [&] {
        return j.object([&](const std::string& key) { return key == "message" ? j.value(&msg) : j.value(); });
    });
    id_or_error = msg.empty() ? "unexpected answer" : msg;
    return false;
}

std::string lookup_url(const std::string& base, const std::string& procedure, const std::string& input_json) {
    std::string u = base + "/" + procedure;
    if (!input_json.empty()) u += "?input=" + fetch::percent_encode("{\"json\":" + input_json + "}");
    return u;
}

std::string model_search(const std::string& name) {
    std::string s = name;
    for (const char* mark : {"(R)", "(r)", "(TM)", "(tm)", "CPU", "Processor"})
        for (size_t at; (at = s.find(mark)) != std::string::npos;) s.erase(at, strlen(mark));
    if (const size_t at = s.find('@'); at != std::string::npos) s.resize(at);
    for (size_t open; (open = s.find('(')) != std::string::npos;) {   // "(TGL GT2)", "(RADV NAVI22)"
        const size_t close = s.find(')', open);
        s.erase(open, close == std::string::npos ? std::string::npos : close - open + 1);
    }
    // Words; a model is the last word with a digit, with the word before it
    // when that is short and has none ("RTX 3060", "Ryzen 7 5800X": "5800X").
    std::vector<std::string> w;
    for (size_t i = 0; i < s.size();) {
        while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
        size_t e = i;
        while (e < s.size() && !std::isspace((unsigned char)s[e])) ++e;
        if (e > i) w.push_back(s.substr(i, e - i));
        i = e;
    }
    auto digit = [](const std::string& t) { return std::any_of(t.begin(), t.end(), [](char c) { return std::isdigit((unsigned char)c); }); };
    for (size_t k = w.size(); k-- > 0;) {
        if (!digit(w[k]) || (w[k].size() <= 2 && k + 1 < w.size()) || w[k].find("-Core") != std::string::npos) continue;
        if (k > 0 && !digit(w[k - 1]) && w[k - 1].size() <= 3 && std::isupper((unsigned char)w[k - 1][0]))
            return w[k - 1] + " " + w[k];
        return w[k];
    }
    std::string all;   // no model number ("Iris Xe Graphics"): the words without the maker
    for (size_t k = w.size() > 1 ? 1 : 0; k < w.size(); ++k) all += (all.empty() ? "" : " ") + w[k];
    return all;
}

std::vector<std::string> emuready_headers(const std::string& version, const std::string& token,
                                          const std::string& api_key, bool post, bool shown) {
    std::vector<std::string> h = {"User-Agent: Xermu/" + version, "Accept: application/json"};
    if (post) h.push_back("Content-Type: application/json");
    if (!api_key.empty()) h.push_back("x-api-key: " + (shown ? std::string("<hidden>") : api_key));
    if (post && !token.empty()) h.push_back("Authorization: Bearer " + (shown ? std::string("<hidden>") : token));
    return h;
}

std::string host_os_version() {
#ifdef _WIN32
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto fn = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")));
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (!fn || fn(&v) != 0) return {};
    return std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber);
#else
    utsname u{};
    return uname(&u) == 0 ? std::string(u.release) : std::string();
#endif
}

std::string host_cpu_name() {
#ifdef XERMU_REPORT_CPUID
    unsigned regs[12] = {};
    for (unsigned k = 0; k < 3; ++k) {
#ifdef _MSC_VER
        int r[4];
        __cpuid(r, int(0x80000002u + k));
        memcpy(regs + k * 4, r, sizeof r);
#else
        if (!__get_cpuid(0x80000002u + k, &regs[k * 4], &regs[k * 4 + 1], &regs[k * 4 + 2], &regs[k * 4 + 3])) return {};
#endif
    }
    char b[49] = {};
    memcpy(b, regs, 48);
    std::string s = b;
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
#else
    std::ifstream f("/proc/cpuinfo");   // ARM64 Linux: no brand string
    for (std::string line; std::getline(f, line);)
        if (line.rfind("model name", 0) == 0 || line.rfind("Model", 0) == 0)
            if (const size_t c = line.find(':'); c != std::string::npos) return line.substr(c + 2);
    return {};
#endif
}

} // namespace frontend::report
