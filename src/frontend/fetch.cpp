// fetch.cpp — helpers for fetched data (fetch.hpp).
#include "frontend/fetch.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/sha1.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace frontend::fetch {

bool read_bytes(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

bool write_kv(const fs::path& p, const std::vector<std::pair<std::string, std::string>>& kv) {
    std::ofstream f(p, std::ios::trunc);
    if (!f) return false;
    for (const auto& [k, v] : kv) {
        std::string one = v;
        std::replace(one.begin(), one.end(), '\n', ' ');
        f << k << '=' << one << '\n';
    }
    return bool(f);
}

std::string now_iso() {
    const std::time_t t = std::time(nullptr);
    char b[32];
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

void force_remove_all(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return;
#ifdef _WIN32
    for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add, ec);
#endif
    fs::remove_all(p, ec);
}

int run_process(const std::vector<std::string>& args, const fs::path& log) {
#ifdef _WIN32
    std::wstring cmd;
    for (const std::string& a : args) {
        std::wstring w = path_from_utf8(a).wstring();
        if (!cmd.empty()) cmd += L' ';
        cmd += L'"';
        for (wchar_t c : w) { if (c == L'"') cmd += L'\\'; cmd += c; }
        cmd += L'"';
    }
    SetEnvironmentVariableW(L"GIT_TERMINAL_PROMPT", L"0");
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (out != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        si.hStdInput = nullptr;
    }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    const BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return int(code);
#else
    std::vector<char*> argv;
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::vector<std::string> env_s;
    for (char** e = environ; e && *e; ++e)
        if (std::strncmp(*e, "GIT_TERMINAL_PROMPT=", 20) != 0) env_s.emplace_back(*e);
    env_s.emplace_back("GIT_TERMINAL_PROMPT=0");
    std::vector<char*> envp;
    for (std::string& e : env_s) envp.push_back(e.data());
    envp.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid = 0;
    const int rc = posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status)) return 1;
    const int code = WEXITSTATUS(status);
    return code == 127 ? -1 : code;   // 127: the shell's "not found" (posix_spawnp reports it so on glibc)
#endif
}

std::string percent_encode(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') { o += char(c); continue; }
        char b[4];
        snprintf(b, sizeof b, "%%%02X", c);
        o += b;
    }
    return o;
}

std::string curl_quoted(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') o += '\\';
        o += c;
    }
    return o + "\"";
}

std::string sha1_hex(std::string_view data) {
    sha1_detail::SHA1_CTX ctx;
    sha1_detail::sha1_init(&ctx);
    sha1_detail::sha1_update(&ctx, reinterpret_cast<const uint8_t*>(data.data()), data.size());
    uint8_t d[20];
    sha1_detail::sha1_final(&ctx, d);
    std::string o;
    char b[3];
    for (uint8_t v : d) { snprintf(b, sizeof b, "%02x", v); o += b; }
    return o;
}

std::vector<std::string> curl_https() {
    return {"curl", "-sS", "-f", "-L", "--proto", "=https", "--proto-redir", "=https", "--retry", "2"};
}

namespace {
// A file only its owner can read (a token in a curl config).
bool write_private(const fs::path& p, const std::string& data) {
#ifdef _WIN32
    std::ofstream f(p, std::ios::binary | std::ios::trunc);   // the user's own folder
    f << data;
    return bool(f);
#else
    const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    bool ok = ::fchmod(fd, 0600) == 0;
    for (size_t at = 0; ok && at < data.size();) {
        const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        at += ok ? size_t(n) : 0;
    }
    return ::close(fd) == 0 && ok;
#endif
}
std::string one_line(std::string s) {   // no header or URL injection through line breaks
    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n'; }), s.end());
    return s;
}
} // namespace

HttpResponse http_request(const HttpRequest& req, const fs::path& work_dir) {
    HttpResponse r;
    const bool local = req.url.rfind("http://127.0.0.1:", 0) == 0;
    if (!local && req.url.rfind("https://", 0) != 0) { r.error = "not an HTTPS URL"; return r; }
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    const fs::path cfg = work_dir / "request.cfg", body = work_dir / "request.body", out = work_dir / "response.body",
                   log = work_dir / "request.log";
    std::string c = "url = " + curl_quoted(one_line(req.url)) + "\n";
    for (const std::string& h : req.headers) c += "header = " + curl_quoted(one_line(h)) + "\n";
    if (!req.body.empty()) c += "data-binary = " + curl_quoted("@" + path_to_utf8(body)) + "\n";
    c += "output = " + curl_quoted(path_to_utf8(out)) + "\n";
    c += "write-out = \"\\nHTTP %{http_code}\"\n";
    fs::remove(out, ec);
    if (!write_private(cfg, c) || (!req.body.empty() && !write_private(body, req.body))) {
        r.error = "cannot write the request";
    } else {
        const int code = run_process({"curl", "-sS", "--proto", local ? "=http" : "=https", "--max-time", "60", "-K",
                                      path_to_utf8(cfg)}, log);
        std::string text;
        read_bytes(log, text);
        const size_t at = text.rfind("HTTP ");
        if (at != std::string::npos) r.status = std::atoi(text.c_str() + at + 5);
        r.error = text.substr(0, at == std::string::npos ? text.size() : at);
        while (!r.error.empty() && std::isspace((unsigned char)r.error.back())) r.error.pop_back();
        if (code == -1) r.error = "curl is not installed";
        else if (r.status == 0 && r.error.empty()) r.error = "no answer (curl exit code " + std::to_string(code) + ")";
        read_bytes(out, r.body);
    }
    fs::remove(cfg, ec);
    fs::remove(body, ec);
    fs::remove(out, ec);
    fs::remove(log, ec);
    return r;
}

Task::~Task() {
    if (thread_.joinable()) thread_.detach();   // a fetch in progress ends with the process
}

bool Task::start(std::string id, std::function<bool(std::string& message)> work) {
    if (running()) return false;
    if (thread_.joinable()) thread_.join();
    auto job = std::make_shared<Job>();
    job->id = std::move(id);
    job_ = job;
    thread_ = std::thread([job, work = std::move(work)] {
        job->ok = work(job->message);
        job->finished.store(true);
    });
    return true;
}

bool Task::take_result(bool& ok, std::string& message) {
    if (!job_ || !job_->finished.load() || job_->taken) return false;
    job_->taken = true;
    ok = job_->ok;
    message = job_->message;
    if (thread_.joinable()) thread_.join();
    return true;
}

} // namespace frontend::fetch
