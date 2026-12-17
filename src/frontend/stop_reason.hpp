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
#include <vector>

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
    bool        modified_xbe = false;  // its XBE fails its own digests: a bad dump or a patch (xbe_integrity.hpp)
    std::string modified_detail;
    std::string launch_target;         // LaunchMissing: what it asked for
    bool        unhandled = false;     // HLE: stopped on an exception nothing handled (a bug check)
    uint32_t    exception_code = 0, exception_address = 0;
    std::vector<std::string> failed_opens;   // the last files it could not open, oldest first (HLE)
    std::string log_path;              // the log file written now; "" none
};

struct StopMessage {
    std::string title;
    std::string text;
};

// The NTSTATUS codes of CPU exceptions, as words ("" unknown).
inline const char* exception_name(uint32_t code) {
    switch (code) {
    case 0xC0000005: return "access violation";
    case 0xC000001D: return "illegal instruction";
    case 0xC0000094: return "divide-by-zero";
    case 0xC0000095: return "integer overflow";
    case 0xC0000096: return "privileged instruction";
    case 0xC00000FD: return "stack overflow";
    case 0xC000008C: return "array bounds exception";
    case 0xC000008E: return "floating-point divide-by-zero";
    case 0xC0000090: return "floating-point invalid operation";
    case 0xC0000091: return "floating-point overflow";
    case 0xC0000093: return "floating-point underflow";
    case 0xC000008F: return "floating-point inexact result";
    case 0x80000003: return "breakpoint";
    case 0x80000004: return "single step";
    case 0x80000002: return "misaligned data access";
    default: return "";
    }
}

inline StopMessage explain_stop(const StopFacts& f) {
    const std::string name = f.title.empty() ? std::string("The title") : f.title;
    StopMessage m;
    std::string what, cause, tries;
    if (f.kind == StopFacts::Kind::LaunchMissing) {
        m.title = "The title could not go on";
        what = name + " asked to start " + (f.launch_target.empty() ? std::string("another XBE") : f.launch_target) +
               ", which is not on its disc or hard disk.";
    } else if (f.unhandled) {
        m.title = "The title crashed";
        const char* word = exception_name(f.exception_code);
        char exc[96];
        if (*word) snprintf(exc, sizeof exc, "an unhandled %s at 0x%08X", word, f.exception_address);
        else snprintf(exc, sizeof exc, "an unhandled exception 0x%08X at 0x%08X", f.exception_code, f.exception_address);
        what = name + " stopped on " + exc + ", and the Xbox stopped with it.";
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
        cause += std::string(cause.empty() ? "" : "\n\n") + "Its XBE is not as mastered (" + f.modified_detail +
                 "): the image may be a bad dump, or patched.  Try another dump or the original XBE.";
    if (cause.empty())
        tries = "Xermu doesn't know why.  Restart the title; if it stops again, the log may say why.";
    else
        tries = "Then restart the title.";
    std::string opens;
    if (!f.failed_opens.empty()) {
        opens = "The last files it could not open:";
        for (const std::string& o : f.failed_opens) opens += "\n  " + o;
        opens += "\n\n";
    }
    std::string log = f.log_path.empty()
                          ? "No log file is written now: choose a log level in Settings > General, then restart the title to log it."
                          : "The log: " + f.log_path;
    m.text = what + "\n\n" + (cause.empty() ? "" : cause + "\n\n") + tries + "\n\n" + opens + log;
    return m;
}

// The running bar's line when a title thread stopped on something nothing
// handled (HLE's seh_park: `what` is "exception" for an exception, else the
// I/O or handler step that went wrong).  States what happened, no cause.
inline std::string parked_thread_line(const std::string& what, uint32_t code, uint32_t address, uint32_t more) {
    char buf[256];
    const char* name = exception_name(code);
    if (what.rfind("exception", 0) == 0 && *name)
        snprintf(buf, sizeof buf, "A title thread stopped on an unhandled %s at 0x%08X", name, address);
    else if (what.rfind("exception", 0) == 0)
        snprintf(buf, sizeof buf, "A title thread stopped on an unhandled exception 0x%08X at 0x%08X", code, address);
    else
        snprintf(buf, sizeof buf, "A title thread stopped: unhandled %s (0x%08X) at 0x%08X", what.c_str(), code, address);
    std::string s = buf;
    if (more) s += " (" + std::to_string(more) + " more thread" + (more > 1 ? "s" : "") + " stopped)";
    return s + "; the title may not continue";
}

// The running bar's line for files a title could not open on D:: the miss
// only, not what it may have caused.
inline std::string missing_files_line(const std::string& first, uint32_t misses) {
    std::string s = "The title could not open " + (first.empty() ? std::string("a file on D:") : first);
    if (misses > 1) s += " (" + std::to_string(misses - 1) + " more missing on D:)";
    else s += " (missing on D:)";
    return s;
}

} // namespace frontend
