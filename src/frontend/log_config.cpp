#include "frontend/log_config.hpp"

namespace frontend {

LogConfig resolve_log_config(const std::string& level_setting, const std::string& file_setting,
                             const LogCli& cli, const std::string& pref_dir) {
    LogConfig c;
    const std::string& text = !cli.level.empty() ? cli.level : level_setting;
    bool on = !kProductionLogging;
    c.level = xlog::Level::debug;
    if (text == "off") on = false;
    else if (xlog::parse_level(text.c_str(), c.level)) on = true;
    // ("default", empty or unknown: the build's default.)
    if (cli.console && !on) {
        on = true;
        c.level = xlog::Level::debug;
    }
    if (!on) return c;

    const std::string& explicit_file = !cli.file.empty() ? cli.file : file_setting;
    c.file = !explicit_file.empty() ? explicit_file
           : !pref_dir.empty()      ? pref_dir + kLogFileName
                                    : std::string();
    // Production: the file, plus the console on request.  Development: the
    // console, plus the file when one is named.
    const bool to_file = (kProductionLogging || !explicit_file.empty()) && !c.file.empty();
    const bool to_console = !kProductionLogging || cli.console;
    c.sinks = (to_file ? unsigned(xlog::SINK_FILE) : 0u) | (to_console ? unsigned(xlog::SINK_CONSOLE) : 0u);
    if (!to_file) c.file.clear();
    return c;
}

bool apply_log_config(const LogConfig& c) {
    bool ok = true;
    if (c.sinks & xlog::SINK_FILE) ok = xlog::open_file(c.file.c_str(), kLogFileMaxBytes);
    else xlog::close_file();
    xlog::set_level(c.level);
    xlog::set_sinks(c.sinks);
    return ok;
}

} // namespace frontend
