// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Signals -- process termination signals.
//
// POSIX: SIGTERM / SIGINT / SIGHUP are turned into ONE call of the owner-supplied callback (the daemon's
// existing "stop this process, and say why" step), and SIGPIPE is ignored so a write to a closed socket
// surfaces as an error return, not a process kill.
//
// Mechanism (async-signal-safe by construction): the signal handler does exactly one write(2) of the
// signal number to a self-pipe -- nothing else. A dedicated watcher thread blocks in read(2) on the other
// end and calls the callback from ordinary thread context, where logging, locks and
// std::stop_source::request_stop() are all legal. No malloc, no locks, no stdio in handler context.
//
// Windows: SIGTERM only -- a CRT handler calls the owner's callback synchronously
// on the raising thread (so the line is logged BEFORE anything else), then the default SIGTERM action ends the
// process; it does not become a graceful stop. A TerminateProcess can never be logged by its victim. SIGINT /
// SIGBREAK / console close stay with the SetConsoleCtrlHandler logic in main.cpp, which has Windows-specific
// teardown-wait semantics that the CRT's own console handler would override (it reports Ctrl+C handled).

namespace kaarne::Platform
{
    // `reason` is a string literal naming the signal ("sigterm", "sigint", "sighup"); it is never null.
    // POSIX: called on the watcher thread, once per delivered signal. Windows: called on the raising thread, once, and
    // must make its output durable itself (the process terminates right after it returns).
    using TerminationCallback = void (*)(const char* reason);

    // Install the handlers and start the watcher thread. Calling it again replaces the callback.
    void install_termination_handlers(TerminationCallback on_terminate);

    // Restore the default dispositions and join the watcher thread. For tests; production never calls it.
    void uninstall_termination_handlers();

    // Ignore SIGPIPE for the whole process (idempotent). No-op on Windows.
    void ignore_sigpipe();

    // True when the SIGPIPE disposition is currently SIG_IGN (always false on Windows). For tests.
    [[nodiscard]] bool sigpipe_is_ignored();

    // No C runtime or Windows error dialog may ever block this process.
    // A daemon drain thread that hit abort() while holding dispatch_mutex made the DEBUG CRT put up a modal
    // "abort() has been called" box; the thread waited on it and every route that needed the mutex
    // hung behind it. A dead process is restarted and visible; a process behind a dialog is neither.
    // Windows: abort() writes no message box and reports no fault (_set_abort_behavior), CRT asserts / errors /
    // warnings go to stderr (_CrtSetReportMode/_CrtSetReportFile, Debug CRT only -- no-ops in Release), CRT runtime
    // errors go to stderr (_set_error_mode), and the system's critical-error / GP-fault / open-file boxes are off
    // (SetErrorMode -- process-wide, and inherited by every child process this one starts). Process-global, idempotent;
    // call it first in main, before any thread exists. abort() then runs the SIGABRT handler and ends the process
    // with exit code 3. POSIX: a no-op (no dialogs there).
    void suppress_crash_dialogs();
} // namespace kaarne::Platform
