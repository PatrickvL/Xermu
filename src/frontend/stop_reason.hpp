#pragma once
// ---------------------------------------------------------------------------
// stop_reason.hpp — the message when a title stops on its own: what
// happened, the likely cause, what to try, where the log is.
//
// A cause is named only when Xermu detected it (files the title could not
// find on D:, a modified XBE, a launch target that is not there); what the
// title asked for (the dashboard, a halt) is said as such.  Otherwise the message says Xermu doesn't know why
// and points at the log.  SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include "frontend/title_watch.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

namespace frontend {

struct StopFacts {
    enum class Kind {
        Halted,          // the guest stopped running (HLE: firmware_return says how it asked to)
        LaunchMissing,   // the title asked to start an XBE that is not there
    } kind = Kind::Halted;
    // HLE: the title's HalReturnToFirmware routine (-1 none: a crash or a
    // halt of its own).  0 halt, 1 reboot, 2 quick reboot, 3 debugger
    // reboot (with no launch path: the dashboard), 4 fatal error.
    int32_t     firmware_return = -1;
    std::string title;                 // "" the title
    uint32_t    eip = 0, eax = 0;      // Halted: where
    uint32_t    missing_files = 0;     // files the title could not open on D: (HLE, its folder as D:)
    std::string first_missing;
    bool        modified_xbe = false;  // its XBE fails its own digests (xbe_integrity.hpp)
    std::string modified_detail;
    std::string launch_target;         // LaunchMissing: what it asked for
    std::string log_path;              // the log file written now; "" none
};

struct StopMessage {
    std::string title;
    std::string text;
};

inline StopMessage explain_stop(const StopFacts& f) {
    const std::string name = f.title.empty() ? std::string("The title") : f.title;
    StopMessage m;
    std::string what, cause, tries;
    if (f.kind == StopFacts::Kind::LaunchMissing) {
        m.title = "The title could not go on";
        what = name + " asked to start " + (f.launch_target.empty() ? std::string("another XBE") : f.launch_target) +
               ", which is not on its disc or hard disk.";
    } else if (f.firmware_return >= 1 && f.firmware_return <= 3) {
        m.title = "The title asked for the dashboard";
        what = name + " asked to go to the Xbox dashboard, as titles do to show a disc or system error.  "
                      "There is no dashboard in this mode.";
    } else if (f.firmware_return == 4) {
        m.title = "The title reported a fatal error";
        what = name + " stopped the Xbox with a fatal error.";
    } else if (f.firmware_return == 0) {
        m.title = "The title halted the Xbox";
        what = name + " asked the Xbox to halt.";
    } else {
        m.title = "The title stopped";
        char regs[96];
        snprintf(regs, sizeof regs, " (EIP=0x%08X, EAX=0x%08X)", f.eip, f.eax);
        what = name + " stopped running" + regs + ".";
    }
    // Causes Xermu saw, likeliest first.
    if (f.missing_files) {
        cause = missing_data_hint(f.first_missing, f.missing_files);
    } else if (f.kind == StopFacts::Kind::LaunchMissing) {
        cause = "Its files may be incomplete: load the complete game folder or its XISO.";
    }
    if (f.modified_xbe)
        cause += std::string(cause.empty() ? "" : "\n\n") + "Its XBE is modified (" + f.modified_detail +
                 "): a patch may be the cause.  Try the original XBE.";
    if (cause.empty())
        tries = "Xermu doesn't know why.  Restart the title; if it stops again, the log may say why.";
    else
        tries = "Then restart the title.";
    std::string log = f.log_path.empty()
                          ? "No log file is written now: choose a log level in Settings > General, then restart the title to log it."
                          : "The log: " + f.log_path;
    m.text = what + "\n\n" + (cause.empty() ? "" : cause + "\n\n") + tries + "\n\n" + log;
    return m;
}

} // namespace frontend
