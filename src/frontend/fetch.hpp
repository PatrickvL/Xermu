#pragma once
// ---------------------------------------------------------------------------
// fetch.hpp — helpers for the data the frontend fetches on the user's
// request into the user's folder (patch_db.hpp, title_db.hpp): files,
// key=value records, a child process (curl, git) and a minimal JSON reader.
// ---------------------------------------------------------------------------
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace frontend::fetch {

bool read_bytes(const std::filesystem::path& p, std::string& out);
bool write_kv(const std::filesystem::path& p, const std::vector<std::pair<std::string, std::string>>& kv);
// The time now as "2026-12-26T12:00:00Z".
std::string now_iso();
// Removes a tree, read-only files too (git's pack files on Windows).
void force_remove_all(const std::filesystem::path& p);
// Runs a program (looked up in PATH) with its output into `log`, no input,
// GIT_TERMINAL_PROMPT=0.  Its exit code; -1 when it is not installed.
int run_process(const std::vector<std::string>& args, const std::filesystem::path& log);
std::string percent_encode(const std::string& s);
// A path in a curl config line: quoted, '\' and '"' escaped.
std::string curl_quoted(const std::string& s);
std::string sha1_hex(std::string_view data);
// curl over HTTPS only (redirects too), failing on HTTP errors, retrying.
std::vector<std::string> curl_https();

// One HTTP request through curl (compat_report.hpp): the URL, headers and
// body go in a config file in `work_dir` (owner-only, removed after), never
// on the command line.  HTTPS only; plain HTTP only to 127.0.0.1 (a local
// mock server).  A body makes it a POST.  status 0: no answer (error says why).
struct HttpRequest {
    std::string url, body;
    std::vector<std::string> headers;   // "Name: value"
};
struct HttpResponse {
    int status = 0;
    std::string body, error;
};
HttpResponse http_request(const HttpRequest& req, const std::filesystem::path& work_dir);

// A fetch on a thread of its own: `work` returns success and sets its
// message.  One at a time.
class Task {
public:
    ~Task();
    bool start(std::string id, std::function<bool(std::string& message)> work);   // false while one runs
    bool running() const { return job_ && !job_->finished.load(); }
    std::string id() const { return job_ ? job_->id : std::string(); }
    // Once per fetch, when it is over: true and `ok`, `message`.
    bool take_result(bool& ok, std::string& message);

private:
    struct Job {
        std::string id;
        std::atomic<bool> finished{false};
        bool ok = false, taken = false;
        std::string message;
    };
    std::shared_ptr<Job> job_;
    std::thread thread_;
};

// A minimal JSON reader: strings, literals and skipped values, bounded in
// depth (archive.org's metadata, the title databases).
struct Json {
    std::string_view s;
    size_t i = 0;
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) ++i; }
    bool lit(char c) {
        ws();
        if (i >= s.size() || s[i] != c) return false;
        ++i;
        return true;
    }
    static void utf8(std::string& o, uint32_t cp) {
        if (cp < 0x80) { o += char(cp); return; }
        if (cp < 0x800) { o += char(0xC0 | cp >> 6); }
        else {
            if (cp < 0x10000) { o += char(0xE0 | cp >> 12); }
            else { o += char(0xF0 | cp >> 18); o += char(0x80 | (cp >> 12 & 0x3F)); }
            o += char(0x80 | (cp >> 6 & 0x3F));
        }
        o += char(0x80 | (cp & 0x3F));
    }
    bool hex4(uint32_t& v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s[i++];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v << 4 | uint32_t(d);
        }
        return true;
    }
    bool str(std::string& out) {
        out.clear();
        if (!lit('"')) return false;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) return false;
            const char e = s[i++];
            uint32_t cp = 0, lo = 0;
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u':
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                    i += 2;
                    if (!hex4(lo) || lo < 0xDC00 || lo >= 0xE000) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(out, cp);
                break;
            default: out += e; break;
            }
        }
        return false;
    }
    // An object: `member(key)` reads each member's value.
    template <class F> bool object(F&& member) {
        if (!lit('{')) return false;
        if (lit('}')) return true;
        std::string key;
        do {
            if (!str(key) || !lit(':') || !member(key)) return false;
        } while (lit(','));
        return lit('}');
    }
    // An array: `element()` reads each element.
    template <class F> bool array(F&& element) {
        if (!lit('[')) return false;
        if (lit(']')) return true;
        do {
            if (!element()) return false;
        } while (lit(','));
        return lit(']');
    }
    // Any value; `text` gets a string's contents or a literal's text.
    bool value(std::string* text = nullptr, int depth = 0) {
        ws();
        if (depth > 32 || i >= s.size()) return false;
        std::string t;
        if (s[i] == '"') {
            if (!str(t)) return false;
            if (text) *text = std::move(t);
            return true;
        }
        if (s[i] == '{' || s[i] == '[') {
            const char close = s[i] == '{' ? '}' : ']';
            const bool object = s[i++] == '{';
            if (lit(close)) return true;
            do {
                if (object && (!str(t) || !lit(':'))) return false;
                if (!value(nullptr, depth + 1)) return false;
            } while (lit(','));
            return lit(close);
        }
        const size_t b = i;
        while (i < s.size() && (std::isalnum((unsigned char)s[i]) || s[i] == '-' || s[i] == '+' || s[i] == '.')) ++i;
        if (text) text->assign(s.substr(b, i - b));
        return i > b;
    }
};

} // namespace frontend::fetch
