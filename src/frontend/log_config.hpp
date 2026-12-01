#pragma once
// Where the frontend's log goes: from the [log] settings, the command line
// (--log-level, --log-file, --debug / --log-console) and the build's default.
// The headless tools (xermu_capture, --headless, --input-test) do not use
// this: they keep logging to the console.
#include "cpu/log.hpp"

#include <cstdint>
#include <string>

namespace frontend {

// THE logging default, one line to change.  Development stage (false): the
// log goes to the console at debug, as it always has; a level chosen in
// [log] level or with --log-level also writes the log file.  Production stage
// (true): logging is off unless [log] level or --log-level turns it on, and
// then it goes to the log file; --debug adds the console.
inline constexpr bool kProductionLogging = false;

// Log file size cap: past it, xermu.log moves to xermu.log.1.
inline constexpr uint64_t kLogFileMaxBytes = 8u << 20;
inline constexpr const char* kLogFileName = "xermu.log";

// [log] level values: "default" (the build's default above), "off", or an
// xlog level name.
inline constexpr const char* kLogLevelNames[] = {"default", "off", "error", "warning", "info", "debug"};

struct LogCli {
    std::string level;      // --log-level, "" if not given
    std::string file;       // --log-file, "" if not given
    bool console = false;   // --debug / --log-console
};

struct LogConfig {
    xlog::Level level = xlog::Level::debug;
    unsigned    sinks = xlog::SINK_NONE;   // SINK_NONE: logging off
    std::string file;                      // used when sinks has SINK_FILE
};

// `level_setting` and `file_setting` are [log] level and file; `pref_dir`
// (with a trailing separator, may be empty) holds the default log file.
LogConfig resolve_log_config(const std::string& level_setting, const std::string& file_setting,
                             const LogCli& cli, const std::string& pref_dir);

// Selects the sinks and the level of `c`, opening its file if it has one.
// False if the log file cannot be opened.
bool apply_log_config(const LogConfig& c);

} // namespace frontend
