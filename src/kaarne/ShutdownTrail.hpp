// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// daemon must never die leaving no closing record in server.log.
// The contract this module helps enforce: every http-daemon exit leaves
// exactly ONE `stopped transport=http reason=<R>` line, whichever exit
// path gets there first:
//   - run_http itself (HttpServer.cpp), when its listen loop returns or
//     its bind fails — the normal case, including Ctrl+C and CTRL_CLOSE
//     once main.cpp's console-ctrl handler has recorded why;
//   - main.cpp's console-ctrl handler, when Windows' CTRL_CLOSE deadline
//     is about to expire before the main thread got that far;
//   - main.cpp's terminate/SIGABRT/SEH handlers (after crash.log).
//
// Deliberately tiny and lock-free (two atomics): it is called from a
// console-ctrl handler thread, a std::terminate handler, a signal handler
// and an unhandled-exception filter — contexts where taking a mutex
// someone else might hold is exactly the wrong thing to do.
namespace kaarne::ShutdownTrail
{
    // Records WHY this process is stopping. First caller wins (a Ctrl+C
    // followed by a window close stays "ctrl-c"). `reason` must point at
    // storage that outlives the process — a string literal.
    void record_stop_reason(const char* reason) noexcept;

    // The recorded reason, or nullptr when nothing has recorded one (for
    // example an in-process test stopping run_http through its own
    // stop_token).
    [[nodiscard]] const char* stop_reason() noexcept;

    // run_http writes its stopped line unconditionally (it runs many times
    // inside one kaarne_tests.exe) and then calls this, so the fallback
    // writers below know the line already exists.
    void mark_stopped_line_written() noexcept;

    // For the fallback writers: returns true exactly once per process, and
    // only if no stopped line has been written or claimed yet. A caller
    // that gets true owns writing the line.
    [[nodiscard]] bool claim_stopped_line() noexcept;

    [[nodiscard]] bool stopped_line_written() noexcept;
} // namespace kaarne::ShutdownTrail
