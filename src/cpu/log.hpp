#pragma once
// ---------------------------------------------------------------------------
// Core logging.  All output from the CPU core goes through xlog::print(),
// which hands complete lines to a process-wide handler (stderr by default)
// if their level is enabled.
//
// print() is line-buffered per thread: a line may be built from several
// calls (e.g. a byte dump), and it is delivered at the level passed for its
// first piece once its '\n' arrives.
// ---------------------------------------------------------------------------

#include <cstdarg>

namespace xlog {

enum class Level { error, warning, info, debug };

// Receives one line, without the trailing newline.
using Handler = void (*)(Level level, const char* line, void* opaque);

// nullptr restores the default handler (stderr).
void set_handler(Handler handler, void* opaque = nullptr);

// Lines above `max_level` are dropped.  Default: Level::warning.
void set_level(Level max_level);
bool enabled(Level level);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
void print(Level level, const char* fmt, ...);

} // namespace xlog
