#pragma once
// ---------------------------------------------------------------------------
// core/stop_request.hpp — a request from outside to end the process cleanly.
//
// POSIX: SIGTERM, SIGINT and SIGHUP only set a flag (and note the sender);
// the main loop polls stop_requested() and leaves through its normal end,
// which closes the hard disk (a qcow2 image writes its gathered data and
// returns its reservation) and the other persistent state.  A second such
// signal ends the process at once, by the signal's default action.
// Windows: the console's Ctrl+C, Ctrl+Break and close/logoff/shutdown events
// do the same; for the last three the handler waits (at most about 4 s, the
// time the system allows) until stop_finished() says the clean end is done.
// ---------------------------------------------------------------------------

namespace xermu {

// Installs the handlers.  Call once, early in main (after any library that
// installs its own, such as SDL: these replace them).
void install_stop_handlers();
// Whether a stop was requested.  Cheap: a relaxed atomic load.
bool stop_requested();
// Logs (info) what requested the stop: the signal and its sender's pid and
// command line where the host tells them.  Once; nothing without a request.
void log_stop_request();
// The clean end is done (Windows: releases a waiting console handler).
void stop_finished();

}  // namespace xermu
