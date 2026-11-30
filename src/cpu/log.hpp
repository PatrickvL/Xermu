#pragma once
// ---------------------------------------------------------------------------
// Logging.  All diagnostic output of Xermu goes through xlog::print(), which
// hands complete lines to the selected sinks if their level is enabled.
// Raw printf/std::cout outside src/tests and src/tools is not allowed (the
// no_raw_prints ctest enforces it).
//
// print() is line-buffered per thread: a line may be built from several
// calls (e.g. a byte dump), and it is delivered at the level passed for its
// first piece once its '\n' arrives.  Prefer building a line and logging it
// once.
//
// Where lines go:
//   - a handler set with set_handler() receives every enabled line (the
//     public CPU interface and the lib86cpu shim use this);
//   - otherwise the built-in sinks selected with set_sinks(): the console
//     (stderr) and/or a log file opened with open_file().  Default: console.
//
// Levels, most to least severe: error, warning, info, debug, trace.  Lines
// above the threshold set with set_level() are dropped (default: warning).
// trace is special: it is for diagnostic traces that are switched on by their
// own environment variable (XERMU_NV2A_MMIO, XERMU_GPU_PUSHER, ...), so the
// threshold does not filter it; it reaches whatever sinks are active.
// ---------------------------------------------------------------------------

#include <cstdarg>
#include <cstdint>

namespace xlog {

enum class Level { error, warning, info, debug, trace };

// Receives one line, without the trailing newline.
using Handler = void (*)(Level level, const char* line, void* opaque);

// nullptr restores the built-in sinks.
void set_handler(Handler handler, void* opaque = nullptr);

// Built-in sinks, combined as a bit mask.
enum Sink : unsigned {
    SINK_NONE    = 0,
    SINK_CONSOLE = 1u << 0,   // stderr
    SINK_FILE    = 1u << 1,   // the file of open_file()
};
void     set_sinks(unsigned sinks);
unsigned sinks();

// Opens (appends to) the log file used by SINK_FILE.  Once the file exceeds
// `max_bytes`, it is renamed to "<path>.1" (replacing an older one) and a
// new file is started; 0 means no limit.  Does not select SINK_FILE.
// Returns false if the file cannot be opened (the file sink then drops).
bool open_file(const char* path, uint64_t max_bytes = 8u << 20);
void close_file();

// Lines above `max_level` are dropped.  Default: Level::warning.
void  set_level(Level max_level);
Level level();
// Whether a line at `level` would go anywhere.
bool enabled(Level level);

// Parses "error", "warning", "info", "debug" or "trace".  Returns false and
// leaves `out` alone for anything else.
bool parse_level(const char* text, Level& out);
const char* level_name(Level level);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
void print(Level level, const char* fmt, ...);
void vprint(Level level, const char* fmt, va_list ap);

// Output the user asked for on the command line (--version): written to
// stdout regardless of the sinks and the level.  Not for diagnostics.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void console(const char* fmt, ...);

// Flushes the built-in sinks (before an abort, say).
void flush();

} // namespace xlog
