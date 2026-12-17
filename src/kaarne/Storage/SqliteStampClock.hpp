// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The stamp-clock seam -- a TEST seam, never constructed by production code.
//
// Every stamp the database writes or compares against "now" on SQLite -- the {NOW} / {NOW_ISO} / {EPOCH('now')} tokens,
// a literal datetime('now', ...), a schema `DEFAULT (strftime(..., 'now'))` and `'start of day'` -- bottoms out in one
// place: the VFS's xCurrentTimeInt64. ScopedStampClock swaps that one function: it registers a wrapper VFS
// ("kaarne-stamp-clock") that delegates EVERY method to the VFS that was the default when the guard was built and
// overrides only xCurrentTime / xCurrentTimeInt64, then makes it the default VFS while the guard lives. No SQL text
// changes, so no store, route or schema is touched.
//
// What holds:
//  * Production is unchanged by construction: nothing registers the wrapper and nobody changes the default VFS unless a
//    ScopedStampClock is constructed, and only tests construct one. With no guard alive, `sqlite3_vfs_find(nullptr)` is
//    the stock VFS, byte for byte what it was before this file existed (tests/storage_stamp_clock_test.cpp proves it).
//  * ONE guard at a time. The VFS swap is process-wide; a second guard while one is alive throws std::logic_error (the
//    guard is then not constructed, so nothing is changed or restored by it).
//  * Which connections see the injected clock: those OPENED while the guard lives (sqlite binds a connection to the
//    default VFS at open). They keep reading it from ANY thread -- a Server's HTTP / drain / worker threads included --
//    for exactly as long as the guard lives; the callback is invoked on whatever thread runs the statement, so it must
//    be thread-safe (read an atomic or a value the test thread owns). Connections opened before the guard, or after it
//    is gone, read the real clock. When the guard dies the wrapper stays registered (static storage, so a connection
//    that outlives the guard never dangles) but its override is cleared: it then passes through to the real clock,
//    and the default VFS is put back to the one that was the default at construction -- also when a case throws while
//    the guard lives (the restore is the destructor's).
//  * How the test binary keeps a case that holds the guard apart from one that needs the real clock: tests/main.cpp
//    makes ONE `doctest::Context::run()` per process, and doctest runs its cases one after the other on that thread;
//    the gate's phases (--kaarne-phase=concurrent / exclusive) and its copies are separate PROCESSES, never threads of
//    one. So a guard lives inside exactly one case and is gone before the next case starts (a case that throws still
//    releases it: the destructor runs on unwind), and a case that needs the real clock never shares a process moment
//    with one that holds the guard. A second guard is refused (std::logic_error), so a leaked or nested one is loud.
//  * SQLite only. A row stamped by PostgreSQL's own clock (to_char(now() ...)) is not reached; the guard is then a
//    harmless no-op for it (the registration is still made, nothing reads it).
//
// The SQL-side 'now' is not the only stamp: a store that formats "now" in C++ (std::time) and binds it is out of the VFS's
// reach, so it calls stamp_unix_now() below instead (WakeEventStore is the one today).
//
// Offsets: SQLite's 'now' is a Julian-day number in milliseconds; unix_ms + 210866760000000 (the Julian-day value of
// 1970-01-01T00:00:00Z, in ms).

#include <cstdint>
#include <functional>

namespace kaarne::Storage
{
    inline constexpr const char* kStampClockVfsName = "kaarne-stamp-clock";

    // The UNIX second a C++-side stamp writer should use ("now" computed in C++ and bound as a parameter, e.g.
    // WakeEventStore's utc_text): the active guard's clock, otherwise std::time(nullptr) -- the very call those writers
    // made before this seam existed, so with no guard alive it returns the real clock, nothing else.
    [[nodiscard]] std::int64_t stamp_unix_now();

    class ScopedStampClock
    {
    public:
        // `unix_now` returns UNIX SECONDS; it is called on every thread that runs a statement reading 'now'.
        explicit ScopedStampClock(std::function<std::int64_t()> unix_now);
        // A fixed instant, e.g. 1768521540 = 2026-01-15T23:59:00Z.
        explicit ScopedStampClock(std::int64_t fixed_unix_seconds);
        ~ScopedStampClock();

        ScopedStampClock(const ScopedStampClock&) = delete;
        ScopedStampClock& operator=(const ScopedStampClock&) = delete;
        ScopedStampClock(ScopedStampClock&&) = delete;
        ScopedStampClock& operator=(ScopedStampClock&&) = delete;

        // True while any guard lives.
        [[nodiscard]] static bool active();
    };
} // namespace kaarne::Storage
