#include "log.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace xlog {
namespace {

struct HandlerSlot {
    Handler handler;
    void*   opaque;
};

std::atomic<HandlerSlot*> g_handler{nullptr};   // nullptr: built-in sinks
std::atomic<int>          g_max_level{static_cast<int>(Level::warning)};
std::atomic<unsigned>     g_sinks{SINK_CONSOLE};

// The file sink.  Its lines are written under the mutex, which also orders
// rotation against writers.
struct FileSink {
    std::mutex  m;
    FILE*       f = nullptr;
    std::string path;
    uint64_t    max_bytes = 0;
    uint64_t    size = 0;
};
FileSink& file_sink() {
    static FileSink* s = new FileSink;   // leaked: lines may arrive during exit
    return *s;
}

// Partial line of the calling thread and the level of its first piece.
thread_local std::string t_line;
thread_local Level       t_line_level = Level::debug;

void write_stream(FILE* f, const char* line, size_t len) {
    // One fwrite per line keeps lines from different threads whole.
    std::string out;
    out.reserve(len + 1);
    out.append(line, len);
    out.push_back('\n');
    std::fwrite(out.data(), 1, out.size(), f);
}

void rotate_locked(FileSink& s) {
    std::fclose(s.f);
    const std::string old = s.path + ".1";
    std::remove(old.c_str());
    std::rename(s.path.c_str(), old.c_str());
    s.f = std::fopen(s.path.c_str(), "ab");
    s.size = 0;
}

void write_file(const char* line, size_t len) {
    FileSink& s = file_sink();
    std::lock_guard<std::mutex> lock(s.m);
    if (!s.f) return;
    if (s.max_bytes && s.size + len + 1 > s.max_bytes && s.size > 0) {
        rotate_locked(s);
        if (!s.f) return;
    }
    write_stream(s.f, line, len);
    std::fflush(s.f);   // a crash must not lose the lines before it
    s.size += len + 1;
}

bool passes(Level level) {
    return level == Level::trace ||
           static_cast<int>(level) <= g_max_level.load(std::memory_order_relaxed);
}

void emit(Level level, const std::string& line) {
    if (!passes(level)) return;
    if (HandlerSlot* slot = g_handler.load(std::memory_order_acquire)) {
        slot->handler(level, line.c_str(), slot->opaque);
        return;
    }
    const unsigned sinks = g_sinks.load(std::memory_order_relaxed);
    if (sinks & SINK_CONSOLE) write_stream(stderr, line.data(), line.size());
    if (sinks & SINK_FILE)    write_file(line.data(), line.size());
}

} // namespace

void set_handler(Handler handler, void* opaque) {
    // Slots are leaked on replacement so that a line being delivered on
    // another thread never sees a freed slot; handlers change rarely.
    HandlerSlot* slot = handler ? new HandlerSlot{handler, opaque} : nullptr;
    g_handler.store(slot, std::memory_order_release);
}

void set_sinks(unsigned sinks) { g_sinks.store(sinks, std::memory_order_relaxed); }
unsigned sinks() { return g_sinks.load(std::memory_order_relaxed); }

bool open_file(const char* path, uint64_t max_bytes) {
    FileSink& s = file_sink();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.f) std::fclose(s.f);
    s.path = path ? path : "";
    s.max_bytes = max_bytes;
    s.f = s.path.empty() ? nullptr : std::fopen(s.path.c_str(), "ab");
    s.size = 0;
    if (!s.f) return false;
    std::fseek(s.f, 0, SEEK_END);
    const long at = std::ftell(s.f);
    s.size = at > 0 ? uint64_t(at) : 0;
    if (s.max_bytes && s.size >= s.max_bytes) rotate_locked(s);
    return s.f != nullptr;
}

void close_file() {
    FileSink& s = file_sink();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.f) std::fclose(s.f);
    s.f = nullptr;
}

void set_level(Level max_level) {
    g_max_level.store(static_cast<int>(max_level), std::memory_order_relaxed);
}

Level level() { return static_cast<Level>(g_max_level.load(std::memory_order_relaxed)); }

bool enabled(Level level) {
    if (!passes(level)) return false;
    return g_handler.load(std::memory_order_relaxed) || g_sinks.load(std::memory_order_relaxed) != SINK_NONE;
}

bool parse_level(const char* text, Level& out) {
    static const Level all[] = {Level::error, Level::warning, Level::info, Level::debug, Level::trace};
    for (Level l : all)
        if (text && !std::strcmp(text, level_name(l))) { out = l; return true; }
    return false;
}

const char* level_name(Level level) {
    switch (level) {
    case Level::error:   return "error";
    case Level::warning: return "warning";
    case Level::info:    return "info";
    case Level::debug:   return "debug";
    case Level::trace:   return "trace";
    }
    return "?";
}

namespace {

// Formats into `buf`, or into `big` when the text does not fit (long hex
// dumps are not truncated); returns the text.
const char* format(char (&buf)[1024], std::string& big, const char* fmt, va_list ap) {
    va_list again;
    va_copy(again, ap);
    const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    const char* text = buf;
    if (n >= int(sizeof buf)) {
        big.resize(size_t(n) + 1);
        std::vsnprintf(&big[0], big.size(), fmt, again);
        text = big.c_str();
    }
    va_end(again);
    return text;
}

} // namespace

void vprint(Level level, const char* fmt, va_list ap) {
    char buf[1024];
    std::string big;
    const char* text = format(buf, big, fmt, ap);

    for (const char* p = text; *p; ) {
        if (t_line.empty()) t_line_level = level;
        const char* nl = p;
        while (*nl && *nl != '\n') ++nl;
        t_line.append(p, nl);
        if (*nl != '\n') break;  // partial line: wait for the rest
        emit(t_line_level, t_line);
        t_line.clear();
        p = nl + 1;
    }
}

void print(Level level, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprint(level, fmt, ap);
    va_end(ap);
}

void console(const char* fmt, ...) {
    char buf[1024];
    std::string big;
    va_list ap;
    va_start(ap, fmt);
    const char* text = format(buf, big, fmt, ap);
    va_end(ap);
    std::fwrite(text, 1, std::strlen(text), stdout);
    std::fflush(stdout);
}

void flush() {
    std::fflush(stderr);
    FileSink& s = file_sink();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.f) std::fflush(s.f);
}

} // namespace xlog
