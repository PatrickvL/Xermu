#pragma once
// ---------------------------------------------------------------------------
// ui_script.hpp — the scripted UI test (xermu --ui-script FILE): the
// frontend runs a script of user actions and checks, one line at a time,
// with its real window (SDL's offscreen driver in the ctest), menus and
// emulated machine.  The exit code says whether every check held.
//
//   # comment
//   key F7                    press and release a key (SDL scancode name),
//                             or a chord: key Ctrl+R (frontend/hotkeys.hpp)
//   click menu:Eject          click a widget when it is drawn and enabled:
//                             menu:<quick menu button>, bar:<running bar
//                             item>, power:<Force stop|Keep waiting>,
//                             settings:AV pack=<label>,
//                             settings:Video modes=<label>,
//                             settings:Override EEPROM,
//                             settings:UI scale=<label>,
//                             settings:Display=<preset label>,
//                             settings:<Display Advanced combo>=<label>
//   menu                      open / close the quick menu
//   settings                  open / close the settings window
//   pick PATH                 the next file dialog picks PATH
//   launch PATH               start PATH as the library does (a double-click)
//   keys +Left Ctrl,+Left Alt,-Left Alt,-Left Ctrl   keys down (+) / up (-) in order
//   pad attach|detach         plug in / pull a virtual gamepad (SDL's)
//   pad button NAME down|up   the last one's button (SDL name: a, start, dpup, ...)
//   pad axis NAME VALUE       the last one's axis (SDL name: leftx, righttrigger, ...)
//   focus lost|gained|minimized|restored   the window's state (as SDL reports it)
//   netplay on|off|auto       force networked play on / off; auto: the NIC decides
//   shot PATH                 write the window (with the UI) to PATH (PNG)
//   wait SECONDS
//   expect WHAT ARGS          wait until it holds (WHAT: state, tray,
//                             disc, notice, setting, avpack, noav, next,
//                             library: over|closed (the library over the title),
//                             picture: the title has shown frames, ide:
//                             instant|accurate, present: <preset> [<monitor>],
//                             uiscale: <percent> (in effect, font built),
//                             picture-rect: <w> <h> (the picture in the window),
//                             shortcuts: open|closed, paused: yes|no, confirm: open|closed (the restart
//                             confirmation), settings: closed|full|side (side:
//                             the right 65 %, translucent), netplay: yes|no (with its badge),
//                             section: <name> (the settings section shown))
//   click widgets also: settings:tab=<section> (its name: Console, Dashboard & BIOS, ...), patches:fetch=<source id>,
//                             patches:import archive|folder (then a pick),
//                             library:patches=<title> (its Game patches window),
//                             patches:<category id>=Use automatically|Only for games I pick,
//                             in the Game patches window: patches:cat:<category id>=settings|on|off,
//                             patches:patch:<category id>:<n>=settings|on|off, patches:pick:<category id>:<n>
//                             (n: the category's n-th patch), patches:reset, patches:close
//                             libpatch:<title> (its Patches cell's menu), in it libpatch:<category id>:<n> (a rival
//                             picked, else switched), libpatch:<category id>:off (a rival category), libpatch:reset|close
//   expect also: patches <text>|closed (the Game patches window's summary has it; none open),
//                             patchini <line> (a line of patches.ini, as written),
//                             libfirst <text> (the library section's first title, as sorted, has it in its path)
//                             page <name> (the settings page shown, e.g. Sources)
//                             libpatches <text> (that title's Patches cell reads it; "off": none on)
//   click widgets also: library:settings=<title> (its Game settings...), settings:this game|all games
//                             (the per-game switch), settings:reset=<setting id> (its "Use all games")
//   click widgets also: library:report=<title>, bar:Report (the Report compatibility dialog), in it
//                             report:rating=<label>, report:lookup, report:send, report:copy, report:close
//   click widgets also: library:sort=<column id>[ desc] (a header click), library:column=<column id>
//                             (the header menu's toggle; ids: library_columns.hpp)
//   click widgets also: bar:Restart, bar:Pause, restart:Restart|Cancel,
//                             settings:Restart now, settings:tab=Hotkeys,
//                             hotkey:<action id>[_alt] (start recording it)
//   click widgets also: settings:Disc conversion=cci|cso|xiso|off, settings:Conversion cache=<GB>,
//                             settings:Clear conversion cache, convert:Cancel (the Converting window)
//   click widgets also: library:<label of an "Other:" boot> (library:Open XISO..., then a pick)
//   click widgets also: bar:Record input to..., bar:Replay input... (then a pick), bar:Don't record at the
//                             next start, bar:Don't replay at the next start, bar:Frame advance, bar:Next frame
//                             (the running bar's Input menu, open or not), settings:Record input to...,
//                             settings:Replay input... (Settings > Emulation)
//   click widgets also: settings:port<N>_device=controller|sbc (Input > Ports), sbc:<button id> (Input >
//                             Steel Battalion: rebind, then key), settings:sbc_defaults (its Reset to defaults)
//   click widgets also: bar:Save state, bar:Load state, bar:Slot <N> (the running bar's State menu)
//   expect also: input <text>|none (the badge of recording, replay and frame advance has it; none shown),
//                             frameadv off|running|paused (frame advance; paused: at the end of a frame),
//                             net <text> (the overlay's network line has it; the overlay on)
//   quit                     end, passed
// Any line may end in "within SECONDS" (default 15): its limit.
//
// UiScript parses and steps the script; the host (script_host.cpp) does the
// actions and answers the checks.  SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

namespace frontend {

struct UiScriptLine {
    int number = 0;
    std::string verb;
    std::string arg;            // the rest of the line (without "within N")
    double within = 15.0;       // seconds
};

// What script_host.cpp does for the script.  run: start or continue `l`; true
// once it is done (an action taken, a check that holds).  `detail` says
// what was seen, for a failure.
struct UiScriptHost {
    virtual ~UiScriptHost() = default;
    virtual bool run(const UiScriptLine& l, bool first, std::string& detail) = 0;
};

class UiScript {
public:
    enum class Status { Running, Passed, Failed };

    // False with `err` on a line it doesn't know.
    bool parse(const std::string& text, std::string& err) {
        std::istringstream in(text);
        std::string raw;
        int n = 0;
        static const char* kVerbs[] = {"key", "click", "menu", "settings", "pick", "launch", "wait", "expect", "quit", "netplay", "shot", "focus", "pad", "keys"};
        while (std::getline(in, raw)) {
            ++n;
            std::string t = trim(raw);
            if (t.empty() || t[0] == '#') continue;
            UiScriptLine l;
            l.number = n;
            const size_t sp = t.find(' ');
            l.verb = t.substr(0, sp);
            l.arg = sp == std::string::npos ? "" : trim(t.substr(sp + 1));
            const size_t w = l.arg.rfind(" within ");
            if (w != std::string::npos) {
                char* end = nullptr;
                const std::string num = l.arg.substr(w + 8);
                const double v = std::strtod(num.c_str(), &end);
                if (end && *end == '\0' && v > 0) { l.within = v; l.arg = trim(l.arg.substr(0, w)); }
            }
            bool known = false;
            for (const char* v : kVerbs) known = known || l.verb == v;
            if (!known) { err = "line " + std::to_string(n) + ": unknown command \"" + l.verb + "\""; return false; }
            lines_.push_back(l);
        }
        return true;
    }

    Status status() const { return status_; }
    const std::string& message() const { return message_; }
    const UiScriptLine* current() const { return at_ < lines_.size() ? &lines_[at_] : nullptr; }
    size_t size() const { return lines_.size(); }

    // Every frame.  Runs the current line (and the next ones that finish at
    // once) until one has to wait.
    Status tick(UiScriptHost& host, uint64_t now_ms) {
        for (int guard = 0; status_ == Status::Running && guard < 64; ++guard) {
            if (at_ >= lines_.size()) { status_ = Status::Passed; message_ = "end of script"; break; }
            const UiScriptLine& l = lines_[at_];
            const bool first = !started_;
            if (first) { started_ = true; since_ms_ = now_ms; }
            if (l.verb == "quit") { status_ = Status::Passed; message_ = "quit at line " + std::to_string(l.number); break; }
            bool done;
            std::string detail;
            if (l.verb == "wait") done = double(now_ms - since_ms_) >= std::strtod(l.arg.c_str(), nullptr) * 1000.0;
            else done = host.run(l, first, detail);
            if (done) { ++at_; started_ = false; continue; }
            if (l.verb != "wait" && double(now_ms - since_ms_) > l.within * 1000.0) {
                status_ = Status::Failed;
                message_ = "line " + std::to_string(l.number) + ": " + l.verb + " " + l.arg + ": not within " +
                           fmt(l.within) + " s" + (detail.empty() ? "" : " (" + detail + ")");
            }
            break;
        }
        return status_;
    }

private:
    std::vector<UiScriptLine> lines_;
    size_t   at_ = 0;
    bool     started_ = false;
    uint64_t since_ms_ = 0;
    Status   status_ = Status::Running;
    std::string message_;

    static std::string trim(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }
    static std::string fmt(double v) {
        std::ostringstream o;
        o << v;
        return o.str();
    }
};

} // namespace frontend
