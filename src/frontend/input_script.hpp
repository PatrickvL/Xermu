#pragma once
// ---------------------------------------------------------------------------
// input_script.hpp — controller 1 input scripts: what xermu_capture replays
// (--input-script, --press, --press-ms) and what the frontend records
// (XERMU_INPUT_RECORD, Settings > Emulation > Record controller input, Input >
// Record input to...) and replays (Input > Replay input...).  One parser and
// one writer for all.
//
// One event per line; blank lines and '#' comments are skipped:
//   T:B[:D]   hold control B from guest millisecond T for D ms (default 150)
//   T:B=V     from guest millisecond T on, control B reads V (until the next
//             T:B= of it); what a recording writes, one line per change
// T may carry a fraction: 1234.567 (µs; recordings stamp the exact device
// time of the change).  The pad reads the = values with the presses on top.
// A device tick is longer than a µs, so a stamp names one tick: a change
// recorded at device time D (the guest samples the pad from tick D + 1
// on) is replayed as tick D + 1 begins (input_replay.hpp), whatever the run
// slices; presses apply between slices.
// B: a b x y black white lt rt (analog 0..255; a press: 255), up down left
// right start back lthumb rthumb (0 / 1; a press: 1), lx ly rx ry (thumb
// sticks, -32768..32767; = only), lx+ lx- ly+ ly- rx+ rx- ry+ ry- (a press
// only: the stick fully deflected).
// ---------------------------------------------------------------------------

#include "devices/usb/xid_gamepad.hpp"
#include "systems/microsoft/xbox/sha1.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace frontend {

struct ScriptControl {
    const char* name;
    int8_t   analog;   // analog[] index, or -1
    uint16_t button;   // XPAD_* bit, or 0
    int8_t   thumb;    // thumb[] index, or -1
    int8_t   dir;      // a stick direction (press only): +1 / -1; 0 otherwise
};
inline constexpr ScriptControl kScriptControls[] = {
    {"a", 0, 0, -1, 0}, {"b", 1, 0, -1, 0}, {"x", 2, 0, -1, 0}, {"y", 3, 0, -1, 0},
    {"black", 4, 0, -1, 0}, {"white", 5, 0, -1, 0}, {"lt", 6, 0, -1, 0}, {"rt", 7, 0, -1, 0},
    {"up", -1, device::usb::XPAD_DPAD_UP, -1, 0}, {"down", -1, device::usb::XPAD_DPAD_DOWN, -1, 0},
    {"left", -1, device::usb::XPAD_DPAD_LEFT, -1, 0}, {"right", -1, device::usb::XPAD_DPAD_RIGHT, -1, 0},
    {"start", -1, device::usb::XPAD_START, -1, 0}, {"back", -1, device::usb::XPAD_BACK, -1, 0},
    {"lthumb", -1, device::usb::XPAD_LEFT_THUMB, -1, 0}, {"rthumb", -1, device::usb::XPAD_RIGHT_THUMB, -1, 0},
    {"lx", -1, 0, 0, 0}, {"ly", -1, 0, 1, 0}, {"rx", -1, 0, 2, 0}, {"ry", -1, 0, 3, 0},
    {"lx+", -1, 0, 0, 1}, {"lx-", -1, 0, 0, -1}, {"ly+", -1, 0, 1, 1}, {"ly-", -1, 0, 1, -1},
    {"rx+", -1, 0, 2, 1}, {"rx-", -1, 0, 2, -1}, {"ry+", -1, 0, 3, 1}, {"ry-", -1, 0, 3, -1},
};
inline constexpr int kScriptControlCount = int(sizeof kScriptControls / sizeof kScriptControls[0]);

inline int32_t script_control_value(const ScriptControl& c, const device::usb::XboxPadInput& p) {
    if (c.analog >= 0) return p.analog[c.analog];
    if (c.button) return (p.buttons & c.button) ? 1 : 0;
    return p.thumb[c.thumb];
}

inline void script_control_set(const ScriptControl& c, int32_t v, device::usb::XboxPadInput& p) {
    if (c.analog >= 0) p.analog[c.analog] = uint8_t(std::clamp(v, 0, 255));
    else if (c.button) p.buttons = uint16_t(v ? p.buttons | c.button : p.buttons & ~c.button);
    else p.thumb[c.thumb] = int16_t(std::clamp(v, -32768, 32767));
}

// Fully pressed: 255, 1, or the stick at its end.
inline void script_control_press(const ScriptControl& c, device::usb::XboxPadInput& p) {
    script_control_set(c, c.analog >= 0 ? 255 : c.button ? 1 : c.dir < 0 ? -32768 : 32767, p);
}

// "1234" or "1234.567" (ms) -> µs; false on anything else.
inline bool script_parse_us(const std::string& s, uint64_t& us) {
    if (s.empty() || !isdigit((unsigned char)s[0])) return false;
    char* end = nullptr;
    us = uint64_t(strtoull(s.c_str(), &end, 10)) * 1000;
    if (*end == '.') {
        uint64_t scale = 100;
        for (++end; isdigit((unsigned char)*end); ++end, scale /= 10) us += uint64_t(*end - '0') * scale;
    }
    return *end == '\0';
}

// "1234" or "1234.567": µs as the ms the script format writes.
inline std::string script_format_ms(uint64_t us) {
    char b[32];
    if (us % 1000) snprintf(b, sizeof b, "%llu.%03u", (unsigned long long)(us / 1000), unsigned(us % 1000));
    else snprintf(b, sizeof b, "%llu", (unsigned long long)(us / 1000));
    return b;
}

struct InputScript {
    // A press from `at` for `len`: µs of guest time, or (--press) scheduler steps.
    struct Press { uint64_t at, len; int8_t control; bool ms; };
    struct Set { uint64_t at; int8_t control; int32_t value; };   // µs
    std::vector<Press> presses;
    std::vector<Set>   sets;      // in time order
    size_t             next = 0;  // the first set not applied yet
    device::usb::XboxPadInput held;      // the sets applied so far
    // A recording's boot clock: XERMU_BOOT_TIME=N on its "# replay:" line
    // (load; "" none), which a replay starts the console with.
    std::string        boot_time;

    bool empty() const { return presses.empty() && sets.empty(); }
    // The script's identity (the save-state key's input_script): a SHA-1
    // of its presses and sets; "" for none.
    std::string digest() const {
        if (empty()) return {};
        std::string b;
        auto put = [&](uint64_t v, int n) { for (int i = 0; i < n; ++i) b += char(uint8_t(v >> (8 * i))); };
        for (const Press& p : presses) { put(p.at, 8); put(p.len, 8); put(uint8_t(p.control), 1); put(p.ms, 1); }
        put(~0ull, 8);
        for (const Set& s : sets) { put(s.at, 8); put(uint8_t(s.control), 1); put(uint32_t(s.value), 4); }
        return sha1_detail::sha1_hex(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    }
    // Guest µs by which the script has done everything: its last set, the
    // end of its last timed press (presses in scheduler steps: not counted).
    uint64_t end_us() const {
        uint64_t end = sets.empty() ? 0 : sets.back().at;
        for (const Press& p : presses)
            if (p.ms) end = std::max(end, p.at + p.len);
        return end;
    }

    // One event: "T:B[:D]" or "T:B=V" (`steps`: --press, T and D in
    // scheduler steps, D defaulting to 10; no = there).
    bool add(const std::string& v, bool steps = false) {
        const size_t c1 = v.find(':');
        if (c1 == std::string::npos) return false;
        const size_t eq = v.find('=', c1);
        const size_t c2 = eq == std::string::npos ? v.find(':', c1 + 1) : std::string::npos;
        const size_t name_end = eq != std::string::npos ? eq : c2;
        const std::string name = v.substr(c1 + 1, name_end == std::string::npos ? std::string::npos : name_end - c1 - 1);
        int control = -1;
        for (int i = 0; i < kScriptControlCount; ++i)
            if (name == kScriptControls[i].name) control = i;
        if (control < 0) return false;
        const ScriptControl& c = kScriptControls[control];
        uint64_t at = 0;
        if (steps) at = strtoull(v.substr(0, c1).c_str(), nullptr, 10);
        else if (!script_parse_us(v.substr(0, c1), at)) return false;
        if (eq != std::string::npos) {   // T:B=V
            if (steps || c.dir) return false;
            const Set s{at, int8_t(control), int32_t(strtol(v.c_str() + eq + 1, nullptr, 10))};
            sets.insert(std::upper_bound(sets.begin(), sets.end(), s,
                                         [](const Set& a, const Set& b) { return a.at < b.at; }), s);
            return true;
        }
        if (c.thumb >= 0 && !c.dir) return false;   // lx etc.: values only
        uint64_t len = steps ? 10 : 150'000;
        if (c2 != std::string::npos) {
            len = strtoull(v.c_str() + c2 + 1, nullptr, 10);
            if (!steps) len *= 1000;
        }
        presses.push_back({at, len, int8_t(control), !steps});
        return true;
    }

    // A script file; `err` names the bad line.
    bool load(const char* path, std::string& err) {
        std::ifstream f(path);
        if (!f) { err = std::string("cannot read input script ") + path; return false; }
        for (std::string v; std::getline(f, v);) {
            while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back();
            if (v.rfind("# replay:", 0) == 0) {
                const size_t b = v.find(" XERMU_BOOT_TIME=");
                if (b != std::string::npos) {
                    const size_t from = b + 17, to = v.find(' ', from);
                    boot_time = v.substr(from, to == std::string::npos ? std::string::npos : to - from);
                    if (boot_time.find_first_not_of("0123456789") != std::string::npos) boot_time.clear();
                }
            }
            if (!v.empty() && v[0] != '#' && !add(v)) {
                err = "bad input script line: " + v;
                return false;
            }
        }
        return true;
    }

    // The pad at guest time `now_us` (step `step`): the sets up to now, the
    // presses held now on top.
    void apply(uint64_t now_us, uint64_t step, device::usb::XboxPadInput& pad) {
        apply_sets(now_us);
        compose(now_us, step, pad);
    }
    void apply_sets(uint64_t now_us) {
        for (; next < sets.size() && sets[next].at <= now_us; ++next)
            script_control_set(kScriptControls[sets[next].control], sets[next].value, held);
    }
    // The pad: the sets applied so far, the presses held now on top.
    void compose(uint64_t now_us, uint64_t step, device::usb::XboxPadInput& pad) const {
        pad.buttons = held.buttons;
        memcpy(pad.analog, held.analog, sizeof pad.analog);
        memcpy(pad.thumb, held.thumb, sizeof pad.thumb);
        for (const Press& p : presses) {
            const uint64_t at = p.ms ? now_us : step;
            if (at >= p.at && at - p.at < p.len) script_control_press(kScriptControls[p.control], pad);
        }
    }
};

// A recording's stamps and device ticks (`tps` ticks a second): µs of tick
// `t` (rounded down), and the tick a stamp names.
inline uint64_t script_us_of_tick(uint64_t t, uint64_t tps) { return t * 1'000'000 / tps; }
inline uint64_t script_tick_of_us(uint64_t us, uint64_t tps) { return (us * tps + 999'999) / 1'000'000; }

// The writer: each change of the pad as T:B=V lines, flushed at once (a
// crash keeps what was played).
class InputRecorder {
public:
    InputRecorder() = default;
    InputRecorder(const InputRecorder&) = delete;
    InputRecorder& operator=(const InputRecorder&) = delete;
    ~InputRecorder() { close(); }

    // A new file at `path` with `header` (its lines '#' comments already).
    bool open(const std::string& path, const std::string& header) {
        close();
        f_ = fopen(path.c_str(), "wx");   // never over an existing file
        if (!f_) return false;
        path_ = path;
        last_ = device::usb::XboxPadInput{};
        put(header);
        return true;
    }
    void close() {
        if (f_) fclose(f_);
        f_ = nullptr;
    }
    bool on() const { return f_ != nullptr; }
    void put(const std::string& text) {
        fwrite(text.data(), 1, text.size(), f_);
        fflush(f_);
    }
    const std::string& path() const { return path_; }
    // A '#' comment line (`text` without the '#').
    void comment(const std::string& text) {
        if (!f_) return;
        put("# " + text + "\n");
    }

    // The pad at guest time `us`: a line per control that changed.
    void record(uint64_t us, const device::usb::XboxPadInput& pad) {
        if (!f_) return;
        std::string line;
        for (const ScriptControl& c : kScriptControls) {
            if (c.dir) continue;
            const int32_t v = script_control_value(c, pad);
            if (v == script_control_value(c, last_)) continue;
            line += script_format_ms(us) + ":" + c.name + "=" + std::to_string(v) + "\n";
        }
        last_ = pad;
        if (!line.empty()) put(line);
    }

private:
    FILE*              f_ = nullptr;
    std::string        path_;
    device::usb::XboxPadInput last_;
};

// A recording's name for a title started from `path` (an archive, a disc
// image, a folder or an XBE in one; "!/" inside an archive): the archive's,
// image's or folder's name without " [!]", other than letters and digits
// '_' (as perf/scripts/allgames_run.sh names its input scripts).
inline std::string input_record_name(std::string path) {
    if (const size_t bang = path.find("!/"); bang != std::string::npos) path.resize(bang);
    while (!path.empty() && (path.back() == '/' || path.back() == '\\')) path.pop_back();
    auto base = [&] { const size_t s = path.find_last_of("/\\"); return s == std::string::npos ? path : path.substr(s + 1); };
    std::string name = base();
    const size_t dot = name.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : name.substr(dot);
    for (char& ch : ext) ch = char(tolower((unsigned char)ch));
    if (ext == ".xbe") {   // the folder it is in
        const size_t s = path.find_last_of("/\\");
        path.resize(s == std::string::npos ? 0 : s);
        name = base();
    } else if (ext == ".7z" || ext == ".zip" || ext == ".rar" || ext == ".iso" || ext == ".xiso") {
        name.resize(dot);
    }
    if (const size_t tag = name.find(" [!]"); tag != std::string::npos) name.erase(tag, 4);
    for (char& ch : name)
        if (!isalnum((unsigned char)ch)) ch = '_';
    return name.empty() ? "Xbox" : name;
}

// Where recordings go: perf/input in Xermu's per-user data folder (beside
// hdd/ and patches/), where perf/scripts/allgames_run.sh looks for them.
inline std::string input_record_dir() {
#ifdef _WIN32
    if (const char* e = getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\xermu\\perf\\input";
#elif defined(__APPLE__)
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/Library/Application Support/xermu/perf/input";
#else
    if (const char* e = getenv("XDG_DATA_HOME"); e && *e) return std::string(e) + "/xermu/perf/input";
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/.local/share/xermu/perf/input";
#endif
    return "input";
}

// `stem` + ".txt", or the first of stem_2.txt, stem_3.txt, ... not there yet.
inline std::string input_record_unused_path(const std::string& stem) {
    std::string p = stem + ".txt";
    for (int n = 2; FILE* f = fopen(p.c_str(), "r"); ++n) {
        fclose(f);
        p = stem + "_" + std::to_string(n) + ".txt";
    }
    return p;
}

} // namespace frontend
