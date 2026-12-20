// core/stop_request.cpp — see stop_request.hpp.
#include "core/stop_request.hpp"

#include "cpu/log.hpp"

#include <atomic>
#include <cstdio>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace xermu {
namespace {

std::atomic<int> g_signal{0};   // the request: a signal number (POSIX) or console event + 1 (Windows)
std::atomic<bool> g_logged{false};
std::atomic<bool> g_finished{false};
static_assert(std::atomic<int>::is_always_lock_free, "the handlers need lock-free atomics");

#ifdef _WIN32
BOOL WINAPI on_console_event(DWORD event) {
    switch (event) {
    case CTRL_C_EVENT: case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT: case CTRL_LOGOFF_EVENT: case CTRL_SHUTDOWN_EVENT:
        break;
    default: return FALSE;
    }
    g_signal.store(int(event) + 1, std::memory_order_relaxed);
    // After a close, logoff or shutdown event returns, the system ends the
    // process: hold it until the main loop's clean end is done.
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
        for (int i = 0; i < 90 && !g_finished.load(std::memory_order_acquire); ++i) Sleep(50);
    return TRUE;
}
#else
std::atomic<long> g_sender{0};  // its sender's pid, 0 when unknown
static_assert(std::atomic<long>::is_always_lock_free, "the handler needs lock-free atomics");
constexpr int k_signals[] = {SIGTERM, SIGINT, SIGHUP};

void on_signal(int sig, siginfo_t* si, void*) {
    if (g_signal.load(std::memory_order_relaxed)) {   // a second request: end now
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    g_sender.store(si ? long(si->si_pid) : 0, std::memory_order_relaxed);
    g_signal.store(sig, std::memory_order_relaxed);
}
#endif

}  // namespace

void install_stop_handlers() {
#ifdef _WIN32
    SetConsoleCtrlHandler(on_console_event, TRUE);
#else
    struct sigaction sa = {};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    for (int s : k_signals) sigaction(s, &sa, nullptr);
#endif
}

bool stop_requested() { return g_signal.load(std::memory_order_relaxed) != 0; }

void log_stop_request() {
    const int s = g_signal.load(std::memory_order_relaxed);
    if (!s || g_logged.exchange(true)) return;
#ifdef _WIN32
    static const char* const names[] = {"Ctrl+C", "Ctrl+Break", "the console's close", "?", "?", "a logoff", "a shutdown"};
    const unsigned e = unsigned(s - 1);
    xlog::print(xlog::Level::info, "[xermu] stopping cleanly: %s\n", e < 7 ? names[e] : "a console event");
#else
    const long pid = g_sender.load(std::memory_order_relaxed);
    char cmd[256] = {};
#ifdef __linux__
    if (pid > 0) {   // its command line, arguments joined by spaces
        char path[40];
        snprintf(path, sizeof path, "/proc/%ld/cmdline", pid);
        if (FILE* f = fopen(path, "rb")) {
            const size_t n = fread(cmd, 1, sizeof cmd - 1, f);
            fclose(f);
            for (size_t i = 0; i + 1 < n; ++i)
                if (!cmd[i]) cmd[i] = ' ';
        }
    }
#endif
    const char* name = s == SIGTERM ? "SIGTERM" : s == SIGINT ? "SIGINT" : s == SIGHUP ? "SIGHUP" : "a signal";
    if (pid > 0)
        xlog::print(xlog::Level::info, "[xermu] stopping cleanly: %s from pid %ld%s%s\n", name, pid, cmd[0] ? ": " : "", cmd);
    else
        xlog::print(xlog::Level::info, "[xermu] stopping cleanly: %s\n", name);
#endif
}

void stop_finished() { g_finished.store(true, std::memory_order_release); }

}  // namespace xermu
