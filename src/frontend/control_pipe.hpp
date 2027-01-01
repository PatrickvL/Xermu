#pragma once
// ---------------------------------------------------------------------------
// control_pipe.hpp — the frontend's control channel for local tools
// (xermu --control-pipe NAME; doc/design/save-states.md, "Control pipe"):
// a running Xermu takes "save", "load" and "list" of save states from a
// debugging session, so that a tool can snapshot and return to a moment
// without the GUI.  Nothing listens unless the flag asks for it.
//
// Local and owner-only:
//   Windows  the named pipe \\.\pipe\NAME: one instance (a name another
//            process holds is refused: FILE_FLAG_FIRST_PIPE_INSTANCE), an
//            access list giving this user alone access, remote clients
//            refused (PIPE_REJECT_REMOTE_CLIENTS).
//   Unix     the socket NAME.sock in $XDG_RUNTIME_DIR (else $TMPDIR, else
//            /tmp), mode 0600; a client of another user is refused (its
//            credentials, SO_PEERCRED / getpeereid); an existing file there
//            that is not this user's socket is refused, not replaced.
// No TCP.  NAME: 1-64 of A-Z a-z 0-9 . _ -.
//
// Protocol: one command per line (UTF-8), one answer each: any lines, then
// a last one starting with "ok" or "error".  The commands (the frontend's,
// App::control_tick):
//   list            the slots and the rolling snapshots
//   save [FILE]     a state now (FILE default control/guest_<ms>.xsav)
//   load FILE       the title starts again into FILE
// FILE ends in .xsav and resolves inside the title's states folder, or
// inside --snapshot-dir (snapshots.hpp, resolve_state_path).
//
// The server runs on a thread of its own; each command waits there for
// the UI thread (take(), once a frame) to answer it, at most
// kAnswerSeconds.  SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace frontend {

// A command from the pipe, answered once from any thread; a request
// dropped unanswered answers "error".
struct ControlRequest {
    std::string line;
    std::promise<std::string> reply;
    std::atomic<bool> answered{false};
    void answer(std::string text) {
        if (answered.exchange(true)) return;
        if (text.empty() || text.back() != '\n') text += '\n';
        reply.set_value(std::move(text));
    }
};
using ControlRequestPtr = std::shared_ptr<ControlRequest>;

// "verb rest": the verb, and the rest trimmed (surrounding quotes dropped).
struct ControlCommand {
    std::string verb, arg;
};
inline ControlCommand parse_control_line(const std::string& line) {
    auto trim = [](const std::string& s) {
        const size_t b = s.find_first_not_of(" \t\r\n");
        return b == std::string::npos ? std::string() : s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
    };
    const std::string t = trim(line);
    ControlCommand c;
    const size_t sp = t.find_first_of(" \t");
    c.verb = t.substr(0, sp);
    if (sp != std::string::npos) c.arg = trim(t.substr(sp));
    if (c.arg.size() >= 2 && c.arg.front() == '"' && c.arg.back() == '"') c.arg = c.arg.substr(1, c.arg.size() - 2);
    return c;
}

inline bool control_name_ok(const std::string& name) {
    if (name.empty() || name.size() > 64) return false;
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    return name != "." && name != "..";
}

// Where NAME listens (the pipe's or the socket's path).
std::string control_endpoint(const std::string& name);

class ControlServer {
public:
    static constexpr int kAnswerSeconds = 120;
    ControlServer();
    ~ControlServer();
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;
    // Listens on NAME; false and `err` when it cannot (a name in use, ...).
    bool start(const std::string& name, std::string& err);
    void stop();
    bool running() const { return thread_.joinable(); }
    const std::string& endpoint() const { return endpoint_; }
    // The commands that came in since the last call (UI thread).
    std::vector<ControlRequestPtr> take();

private:
    struct Os;
    std::unique_ptr<Os> os_;
    std::string endpoint_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mtx_;
    std::vector<ControlRequestPtr> queue_;
    void serve();
    bool session_line(const std::string& line, std::string& answer);   // false: stopping
};

// A client, for tests and tools: sends `line`, reads the answer up to its
// "ok" / "error" line.  False and `err` when it cannot connect.
bool control_request(const std::string& name, const std::string& line, std::string& answer, std::string& err);

} // namespace frontend
