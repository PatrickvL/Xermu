// xlog: sink selection, level filtering, the file sink and its rotation.
#include "log.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)

namespace {

struct Captured {
    std::vector<std::pair<xlog::Level, std::string>> lines;
};
void capture(xlog::Level level, const char* line, void* opaque) {
    static_cast<Captured*>(opaque)->lines.emplace_back(level, line);
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

size_t count_lines(const std::string& s) {
    size_t n = 0;
    for (char c : s) n += c == '\n';
    return n;
}

void test_levels() {
    Captured cap;
    xlog::set_handler(capture, &cap);
    xlog::set_level(xlog::Level::warning);
    CHECK(xlog::level() == xlog::Level::warning);
    CHECK(xlog::enabled(xlog::Level::error));
    CHECK(xlog::enabled(xlog::Level::warning));
    CHECK(!xlog::enabled(xlog::Level::info));
    CHECK(!xlog::enabled(xlog::Level::debug));
    CHECK(xlog::enabled(xlog::Level::trace));   // gated by its own switch
    xlog::print(xlog::Level::error, "e %d\n", 1);
    xlog::print(xlog::Level::info, "dropped\n");
    xlog::print(xlog::Level::debug, "dropped\n");
    xlog::print(xlog::Level::trace, "t\n");
    CHECK(cap.lines.size() == 2);
    CHECK(cap.lines.size() > 0 && cap.lines[0].second == "e 1");
    CHECK(cap.lines.size() > 1 && cap.lines[1].first == xlog::Level::trace);

    // A line built from pieces keeps the level of its first piece.
    cap.lines.clear();
    xlog::set_level(xlog::Level::debug);
    xlog::print(xlog::Level::warning, "a");
    xlog::print(xlog::Level::debug, "b\nc\n");
    CHECK(cap.lines.size() == 2);
    CHECK(cap.lines.size() > 0 && cap.lines[0].second == "ab" && cap.lines[0].first == xlog::Level::warning);
    CHECK(cap.lines.size() > 1 && cap.lines[1].second == "c" && cap.lines[1].first == xlog::Level::debug);

    // Long lines (hex dumps) are not truncated.
    cap.lines.clear();
    const std::string longer(5000, 'x');
    xlog::print(xlog::Level::error, "[%s]\n", longer.c_str());
    CHECK(cap.lines.size() == 1 && cap.lines[0].second.size() == 5002);

    xlog::Level l = xlog::Level::error;
    CHECK(xlog::parse_level("info", l) && l == xlog::Level::info);
    CHECK(xlog::parse_level("trace", l) && l == xlog::Level::trace);
    CHECK(!xlog::parse_level("loud", l) && l == xlog::Level::trace);
    CHECK(!xlog::parse_level(nullptr, l));
    for (xlog::Level v : {xlog::Level::error, xlog::Level::warning, xlog::Level::info, xlog::Level::debug})
        CHECK(xlog::parse_level(xlog::level_name(v), l) && l == v);
    xlog::set_handler(nullptr);
}

void test_sinks(const fs::path& dir) {
    const fs::path log = dir / "xermu.log";
    const std::string path = log.string();

    // No sink: nothing is enabled, not even trace.
    xlog::set_sinks(xlog::SINK_NONE);
    xlog::set_level(xlog::Level::debug);
    CHECK(!xlog::enabled(xlog::Level::error));
    CHECK(!xlog::enabled(xlog::Level::trace));

    // The file sink: only lines within the threshold, appended.
    CHECK(xlog::open_file(path.c_str(), 0));
    xlog::set_sinks(xlog::SINK_FILE);
    CHECK(xlog::sinks() == xlog::SINK_FILE);
    xlog::set_level(xlog::Level::info);
    CHECK(xlog::enabled(xlog::Level::info));
    xlog::print(xlog::Level::info, "first\n");
    xlog::print(xlog::Level::debug, "too verbose\n");
    xlog::print(xlog::Level::error, "second %s\n", "line");
    xlog::flush();
    CHECK(read_file(log) == "first\nsecond line\n");

    // A handler takes over from the sinks.
    Captured cap;
    xlog::set_handler(capture, &cap);
    xlog::print(xlog::Level::error, "to the handler\n");
    xlog::set_handler(nullptr);
    CHECK(cap.lines.size() == 1);
    CHECK(read_file(log) == "first\nsecond line\n");

    // Sink none drops, and reopening appends.
    xlog::set_sinks(xlog::SINK_NONE);
    xlog::print(xlog::Level::error, "nowhere\n");
    xlog::set_sinks(xlog::SINK_FILE);
    CHECK(xlog::open_file(path.c_str(), 0));
    xlog::print(xlog::Level::error, "third\n");
    xlog::close_file();
    CHECK(read_file(log) == "first\nsecond line\nthird\n");
    xlog::print(xlog::Level::error, "closed\n");   // no file: dropped
    CHECK(read_file(log) == "first\nsecond line\nthird\n");

    // Rotation: past the cap the file moves to .1 and a new one starts.
    const fs::path old = dir / "xermu.log.1";
    CHECK(xlog::open_file(path.c_str(), 64));
    for (int i = 0; i < 10; ++i) xlog::print(xlog::Level::error, "line %02d of the log\n", i);
    xlog::close_file();
    CHECK(fs::exists(old));
    std::error_code ec;
    CHECK(fs::file_size(log, ec) <= 64);
    CHECK(fs::file_size(old, ec) <= 64);
    const std::string now = read_file(log);
    CHECK(now.find("line 09 of the log\n") != std::string::npos);
    CHECK(count_lines(now) + count_lines(read_file(old)) <= 10);

    // Opening a file already over the cap rotates it first.
    {
        std::ofstream big(log, std::ios::binary | std::ios::trunc);
        big << std::string(100, 'x') << "\n";
    }
    CHECK(xlog::open_file(path.c_str(), 64));
    xlog::print(xlog::Level::error, "fresh\n");
    xlog::close_file();
    CHECK(read_file(log) == "fresh\n");
    CHECK(read_file(old).size() == 101);

    // An unopenable path fails and the file sink drops.
    CHECK(!xlog::open_file((dir / "no-such-dir" / "x.log").string().c_str(), 0));
    xlog::print(xlog::Level::error, "dropped\n");

    // Console and file together.
    CHECK(xlog::open_file(path.c_str(), 0));
    xlog::set_sinks(xlog::SINK_CONSOLE | xlog::SINK_FILE);
    xlog::print(xlog::Level::warning, "both (this line on stderr is expected)\n");
    xlog::close_file();
    CHECK(read_file(log) == "fresh\nboth (this line on stderr is expected)\n");
}

} // namespace

int main() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / ("xermu_test_xlog_" + std::to_string(
        std::hash<std::string>{}(fs::current_path(ec).string() + std::to_string(std::rand()))));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    test_levels();
    test_sinks(dir);

    xlog::set_sinks(xlog::SINK_CONSOLE);
    xlog::set_level(xlog::Level::warning);
    fs::remove_all(dir, ec);
    if (g_fail) { std::fprintf(stderr, "test_xlog: %d failure(s)\n", g_fail); return 1; }
    std::printf("test_xlog: all passed\n");
    return 0;
}
