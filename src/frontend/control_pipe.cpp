// control_pipe.cpp — the frontend's control channel (control_pipe.hpp):
// a Windows named pipe or a Unix socket, local and owner-only.
#include "frontend/control_pipe.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <sddl.h>
#else
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/un.h>
#  include <unistd.h>
#endif

namespace frontend {

namespace {

constexpr size_t kMaxLine = 8192;

// What came in, as lines; false when a line grows past kMaxLine.
struct LineBuffer {
    std::string acc;
    bool add(const char* p, size_t n, std::vector<std::string>& lines) {
        acc.append(p, n);
        for (size_t nl; (nl = acc.find('\n')) != std::string::npos;) {
            std::string l = acc.substr(0, nl);
            acc.erase(0, nl + 1);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (!l.empty()) lines.push_back(std::move(l));
        }
        return acc.size() <= kMaxLine;
    }
};

// The answer is complete: its last line starts with "ok" or "error".
bool answer_done(const std::string& a) {
    if (a.empty() || a.back() != '\n') return false;
    const size_t start = a.find_last_of('\n', a.size() - 2);
    const std::string last = a.substr(start == std::string::npos ? 0 : start + 1);
    return last.rfind("ok", 0) == 0 || last.rfind("error", 0) == 0;
}

}  // namespace

std::vector<ControlRequestPtr> ControlServer::take() {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<ControlRequestPtr> out;
    out.swap(queue_);
    return out;
}

// One command to the UI thread and its answer back; false when stopping.
bool ControlServer::session_line(const std::string& line, std::string& answer) {
    auto r = std::make_shared<ControlRequest>();
    r->line = line;
    std::future<std::string> f = r->reply.get_future();
    {
        std::lock_guard<std::mutex> lock(mtx_);
        queue_.push_back(std::move(r));   // only the queue holds it: dropped unanswered, the promise breaks
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(kAnswerSeconds);
    while (f.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (stop_) { answer = "error Xermu is closing\n"; return false; }
        if (std::chrono::steady_clock::now() > until) {
            answer = "error no answer within " + std::to_string(kAnswerSeconds) + " s\n";
            return true;
        }
    }
    try {
        answer = f.get();
    } catch (const std::future_error&) {
        answer = "error the command was dropped (the title stopped)\n";
    }
    return true;
}

#ifdef _WIN32
// ---------------------------------------------------------------- Windows --

struct ControlServer::Os {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE stop_ev = nullptr, io_ev = nullptr;
    // An overlapped operation's end, or the stop (the operation cancelled).
    bool wait(OVERLAPPED& ov) {
        HANDLE h[2] = {ov.hEvent, stop_ev};
        if (WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0) return true;
        CancelIoEx(pipe, &ov);
        DWORD n = 0;
        GetOverlappedResult(pipe, &ov, &n, TRUE);
        return false;
    }
    bool io(bool write, void* buf, DWORD len, DWORD& done) {
        OVERLAPPED ov{};
        ov.hEvent = io_ev;
        ResetEvent(io_ev);
        const BOOL ok = write ? WriteFile(pipe, buf, len, nullptr, &ov) : ReadFile(pipe, buf, len, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
        if (!wait(ov)) return false;
        return GetOverlappedResult(pipe, &ov, &done, FALSE) != 0;
    }
    bool write_all(const std::string& s) {
        for (size_t off = 0; off < s.size();) {
            DWORD n = 0;
            if (!io(true, const_cast<char*>(s.data() + off), DWORD(s.size() - off), n) || !n) return false;
            off += n;
        }
        return true;
    }
};

std::string control_endpoint(const std::string& name) { return "\\\\.\\pipe\\" + name; }

ControlServer::ControlServer() : os_(std::make_unique<Os>()) {}
ControlServer::~ControlServer() { stop(); }

bool ControlServer::start(const std::string& name, std::string& err) {
    if (running()) { err = "already listening"; return false; }
    if (!control_name_ok(name)) { err = "a control pipe's name is 1-64 of A-Z a-z 0-9 . _ -"; return false; }
    // This user alone (the token's user SID), no one else: not even the
    // administrators or SYSTEM.
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) { err = "cannot read the process token"; return false; }
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    std::vector<uint8_t> user(len ? len : 1);
    const bool got = len && GetTokenInformation(tok, TokenUser, user.data(), len, &len);
    CloseHandle(tok);
    LPWSTR sid = nullptr;
    if (!got || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid)) {
        err = "cannot read this user's SID";
        return false;
    }
    const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        err = "cannot build the pipe's access list";
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    const std::string ep = control_endpoint(name);
    const std::wstring wname(ep.begin(), ep.end());   // (ASCII: control_name_ok)
    os_->pipe = CreateNamedPipeW(wname.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, &sa);
    const DWORD e = GetLastError();
    LocalFree(sd);
    if (os_->pipe == INVALID_HANDLE_VALUE) {
        // Taken: ACCESS_DENIED (FIRST_PIPE_INSTANCE, or another user's access
        // list) or PIPE_BUSY (this pipe's one instance is already made).
        err = e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY ? ep + " is in use" : "cannot create " + ep + " (error " + std::to_string(e) + ")";
        return false;
    }
    os_->stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    os_->io_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    endpoint_ = ep;
    stop_ = false;
    thread_ = std::thread([this] { serve(); });
    return true;
}

void ControlServer::serve() {
    Os& o = *os_;
    while (!stop_) {
        OVERLAPPED ov{};
        ov.hEvent = o.io_ev;
        ResetEvent(o.io_ev);
        const BOOL c = ConnectNamedPipe(o.pipe, &ov);
        const DWORD e = c ? 0 : GetLastError();
        if (!c && e == ERROR_IO_PENDING) {
            if (!o.wait(ov)) break;
            DWORD n = 0;
            if (!GetOverlappedResult(o.pipe, &ov, &n, FALSE)) { DisconnectNamedPipe(o.pipe); continue; }
        } else if (!c && e != ERROR_PIPE_CONNECTED) {
            DisconnectNamedPipe(o.pipe);
            if (WaitForSingleObject(o.stop_ev, 50) == WAIT_OBJECT_0) break;
            continue;
        }
        LineBuffer lb;
        char buf[1024];
        for (bool going = true; going && !stop_;) {
            DWORD n = 0;
            if (!o.io(false, buf, sizeof buf, n) || !n) break;
            std::vector<std::string> lines;
            if (!lb.add(buf, n, lines)) { o.write_all("error a line longer than " + std::to_string(kMaxLine) + " bytes\n"); break; }
            for (const std::string& l : lines) {
                std::string a;
                going = session_line(l, a);
                if (!o.write_all(a)) going = false;
                if (!going) break;
            }
        }
        DisconnectNamedPipe(o.pipe);
    }
}

void ControlServer::stop() {
    if (!thread_.joinable()) return;
    stop_ = true;
    SetEvent(os_->stop_ev);
    thread_.join();
    CloseHandle(os_->pipe);
    CloseHandle(os_->stop_ev);
    CloseHandle(os_->io_ev);
    os_->pipe = INVALID_HANDLE_VALUE;
    os_->stop_ev = os_->io_ev = nullptr;
    endpoint_.clear();
}

bool control_request(const std::string& name, const std::string& line, std::string& answer, std::string& err) {
    const std::string ep = control_endpoint(name);
    const std::wstring wname(ep.begin(), ep.end());
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 50 && h == INVALID_HANDLE_VALUE; ++i) {
        h = CreateFileW(wname.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(wname.c_str(), 100);
        else if (h == INVALID_HANDLE_VALUE) break;
    }
    if (h == INVALID_HANDLE_VALUE) { err = "cannot open " + ep + " (error " + std::to_string(GetLastError()) + ")"; return false; }
    const std::string out = line + "\n";
    DWORD n = 0;
    bool ok = WriteFile(h, out.data(), DWORD(out.size()), &n, nullptr) && n == out.size();
    answer.clear();
    char buf[1024];
    while (ok && !answer_done(answer)) {
        ok = ReadFile(h, buf, sizeof buf, &n, nullptr) && n;
        if (ok) answer.append(buf, n);
    }
    CloseHandle(h);
    if (!ok) err = "the pipe closed before the answer";
    return ok;
}

#else
// ------------------------------------------------------------------- Unix --

struct ControlServer::Os {
    int fd = -1;
    std::string path;
};

std::string control_endpoint(const std::string& name) {
    std::string base;
    for (const char* v : {"XDG_RUNTIME_DIR", "TMPDIR"})
        if (const char* e = std::getenv(v); e && *e) { base = e; break; }
    if (base.empty()) base = "/tmp";
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    return base + "/" + name + ".sock";
}

namespace {
bool fill_addr(const std::string& path, sockaddr_un& a) {
    std::memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return false;
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return true;
}
bool same_user(int c) {
#if defined(SO_PEERCRED)
    struct ucred cr{};
    socklen_t l = sizeof cr;
    return getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &l) == 0 && cr.uid == geteuid();
#else
    uid_t u = 0;
    gid_t g = 0;
    return getpeereid(c, &u, &g) == 0 && u == geteuid();
#endif
}
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;   // (SO_NOSIGPIPE on the socket)
#endif
bool send_all(int fd, const std::string& s) {
    for (size_t off = 0; off < s.size();) {
        const ssize_t n = ::send(fd, s.data() + off, s.size() - off, kSendFlags);
        if (n <= 0) return false;
        off += size_t(n);
    }
    return true;
}
void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}
}  // namespace

ControlServer::ControlServer() : os_(std::make_unique<Os>()) {}
ControlServer::~ControlServer() { stop(); }

bool ControlServer::start(const std::string& name, std::string& err) {
    if (running()) { err = "already listening"; return false; }
    if (!control_name_ok(name)) { err = "a control pipe's name is 1-64 of A-Z a-z 0-9 . _ -"; return false; }
    const std::string path = control_endpoint(name);
    sockaddr_un a;
    if (!fill_addr(path, a)) { err = path + ": too long for a socket"; return false; }
    // A file there already: this user's socket nothing answers on (left by a
    // run that ended without its cleanup) goes; anything else is refused.
    struct stat st{};
    if (lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) { err = path + " exists and is not this user's socket"; return false; }
        const int t = ::socket(AF_UNIX, SOCK_STREAM, 0);
        const bool live = t >= 0 && ::connect(t, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        if (t >= 0) ::close(t);
        if (live) { err = path + " is in use"; return false; }
        ::unlink(path.c_str());
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { err = "cannot open a socket"; return false; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    // Bound with the umask's mode (connecting takes write permission, which
    // the usual 022 leaves to the owner), then 0600.
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::chmod(path.c_str(), 0600) != 0 || ::listen(fd, 1) != 0) {
        err = "cannot listen on " + path;
        ::close(fd);
        ::unlink(path.c_str());
        return false;
    }
    os_->fd = fd;
    os_->path = path;
    endpoint_ = path;
    stop_ = false;
    thread_ = std::thread([this] { serve(); });
    return true;
}

void ControlServer::serve() {
    while (!stop_) {
        pollfd p{os_->fd, POLLIN, 0};
        if (::poll(&p, 1, 100) <= 0) continue;
        const int c = ::accept(os_->fd, nullptr, nullptr);
        if (c < 0) continue;
        if (!same_user(c)) { ::close(c); continue; }
        no_sigpipe(c);
        LineBuffer lb;
        char buf[1024];
        for (bool going = true; going && !stop_;) {
            pollfd q{c, POLLIN, 0};
            const int r = ::poll(&q, 1, 100);
            if (r == 0) continue;
            if (r < 0) break;
            const ssize_t n = ::recv(c, buf, sizeof buf, 0);
            if (n <= 0) break;
            std::vector<std::string> lines;
            if (!lb.add(buf, size_t(n), lines)) { send_all(c, "error a line longer than " + std::to_string(kMaxLine) + " bytes\n"); break; }
            for (const std::string& l : lines) {
                std::string ans;
                going = session_line(l, ans);
                if (!send_all(c, ans)) going = false;
                if (!going) break;
            }
        }
        ::close(c);
    }
}

void ControlServer::stop() {
    if (!thread_.joinable()) return;
    stop_ = true;
    thread_.join();
    ::close(os_->fd);
    os_->fd = -1;
    struct stat st{};
    if (lstat(os_->path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) ::unlink(os_->path.c_str());
    endpoint_.clear();
}

bool control_request(const std::string& name, const std::string& line, std::string& answer, std::string& err) {
    const std::string path = control_endpoint(name);
    sockaddr_un a;
    if (!fill_addr(path, a)) { err = path + ": too long"; return false; }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        if (fd >= 0) ::close(fd);
        err = "cannot connect to " + path;
        return false;
    }
    no_sigpipe(fd);
    bool ok = send_all(fd, line + "\n");
    answer.clear();
    char buf[1024];
    while (ok && !answer_done(answer)) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        ok = n > 0;
        if (ok) answer.append(buf, size_t(n));
    }
    ::close(fd);
    if (!ok) err = "the socket closed before the answer";
    return ok;
}

#endif

} // namespace frontend
