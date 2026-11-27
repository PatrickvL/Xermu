#include "log.hpp"

#include <atomic>
#include <cstdio>
#include <string>

namespace xlog {
namespace {

void stderr_handler(Level, const char* line, void*) {
    std::fprintf(stderr, "%s\n", line);
}

struct HandlerSlot {
    Handler handler;
    void*   opaque;
};

std::atomic<HandlerSlot*> g_handler{nullptr};   // nullptr: stderr
std::atomic<int>          g_max_level{static_cast<int>(Level::warning)};

// Partial line of the calling thread and the level of its first piece.
thread_local std::string t_line;
thread_local Level       t_line_level = Level::debug;

void emit(Level level, const std::string& line) {
    if (!enabled(level)) return;
    if (HandlerSlot* slot = g_handler.load(std::memory_order_acquire))
        slot->handler(level, line.c_str(), slot->opaque);
    else
        stderr_handler(level, line.c_str(), nullptr);
}

} // namespace

void set_handler(Handler handler, void* opaque) {
    // Slots are leaked on replacement so that a line being delivered on
    // another thread never sees a freed slot; handlers change rarely.
    HandlerSlot* slot = handler ? new HandlerSlot{handler, opaque} : nullptr;
    g_handler.store(slot, std::memory_order_release);
}

void set_level(Level max_level) {
    g_max_level.store(static_cast<int>(max_level), std::memory_order_relaxed);
}

bool enabled(Level level) {
    return static_cast<int>(level) <= g_max_level.load(std::memory_order_relaxed);
}

void print(Level level, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    for (const char* p = buf; *p; ) {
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

} // namespace xlog
