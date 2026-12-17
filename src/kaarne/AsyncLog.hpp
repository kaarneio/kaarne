// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The one writer behind
// kaarne::append_server_log_line (LogPath.hpp).
//
// Why: before this every server.log line was CreateFileW + WriteFile +
// CloseHandle on the CALLER's thread, on a 2 GB file shared by the daemon,
// every nested stdio kaarne.exe and every kaarne_tests gate (~40 open/close
// cycles a second from the daemon alone, 97 % of them run_git lifecycle
// noise). One append blocked in the OS silenced heartbeat, watchdog, exit
// handlers and -- through a line written under dispatch_mutex -- every HTTP
// route at once.
//
// What it is now:
//   * A caller copies its line plus the log-root key into an Entry and
//     pushes it into a bounded ring under ONE leaf mutex (nothing else is
//     ever acquired while it is held, no I/O happens under it). The event
//     time is taken there, at the call, under that same lock -- so the file
//     order of one process's lines is also their time order. A caller never
//     waits for a write.
//   * ONE logger thread per process takes everything queued, formats it
//     ("[YYYY-MM-DD HH:MM:SSZ pid=P tid=T] text") and writes runs of lines
//     with one WriteFile each on ONE append handle it keeps open (reopened on
//     error, on a root change, and when a sibling process rotated the file).
//   * Full ring: the OLDEST entry is dropped and counted; the logger writes
//     `log-dropped=N` once a minute while anything was dropped.
//   * The live file is <root>/.kaarne/logs/recent/server.log; it rolls into
//     recent/server.<n>.log at kRollBytes. On daemon startup -- and only when
//     no other Kaarne process holds the log -- recent/* is appended in bulk
//     into logs/<YYYY-MM-DD>.log by each line's own date and removed
//     (request_startup_rollup()). "No other Kaarne process" is decided by a
//     presence lock, <root>/.kaarne/logs/.writers.lock, that every writer
//     holds open (shared) while it holds a recent/ handle; the roll-up needs
//     it exclusively. The per-port daemon singleton cannot answer that
//     question: nested stdio sidecars and kaarne_tests gates write the same
//     log without ever taking the port.
//   * Orderly exit (atexit) drains the queue with a bounded wait.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::AsyncLog
{
    // Bounded queue: whichever of the two limits is hit first drops the
    // oldest queued line.
    inline constexpr std::size_t kQueueCapacity = 16384;
    inline constexpr std::size_t kQueueMaxBytes = std::size_t{16} * 1024 * 1024;

    // recent/server.log rolls into recent/server.<n>.log once it reaches this
    // size (64 MB).
    inline constexpr std::uint64_t kRollBytes = std::uint64_t{64} * 1024 * 1024;

    // Cadence of the `log-dropped=N` and `helper-process lifecycle` lines.
    inline constexpr std::chrono::seconds kReportInterval{60};

    // Orderly process exit waits at most this long for the queue to drain.
    inline constexpr std::chrono::milliseconds kExitDrainTimeout{2000};

    // Enqueues one line (the text stops at an embedded NUL). `resolution_key`
    // is LogPath's server_log_resolution_key() taken by the caller at the call.
    // Never blocks on I/O, never throws.
    void enqueue(std::string_view line, std::string resolution_key) noexcept;

    // Waits until every line enqueued before this call has been written (or
    // has failed / been dropped), at most `timeout`. True when drained. False
    // on timeout, or when called on the logger thread itself.
    bool flush(std::chrono::milliseconds timeout) noexcept;

    struct Stats
    {
        std::uint64_t enqueued = 0;
        std::uint64_t written = 0;
        std::uint64_t dropped = 0;  // drop-oldest evictions
        std::uint64_t failed = 0;   // no file could be opened / the write failed
        std::uint64_t rotations = 0; // recent/server.log -> server.<n>.log done by THIS process
    };
    [[nodiscard]] Stats stats() noexcept;

    // " log_lines_per_s=<rate since the previous call> log_dropped=<total>" --
    // the heartbeat line's suffix (one caller: main.cpp's heartbeat thread).
    [[nodiscard]] std::string heartbeat_fields();

    // Short-lived helper children (git, sccache): AgentProcess counts their
    // lifecycle events here instead of logging four lines per spawn; the
    // logger writes one `helper-process lifecycle` line per kReportInterval.
    enum class HelperEvent : int
    {
        spawn = 0,
        spawn_env = 1,
        pipe_closed = 2,
        exited = 3,
    };
    void count_helper_lifecycle(HelperEvent event, std::string_view label) noexcept;

    // Daemon startup: queues the recent/ -> logs/<date>.log roll-up for the
    // log root this call resolves. Fire-and-forget; the logger thread runs it
    // in queue order and writes one `log-rollup ...` line with the outcome.
    void request_startup_rollup() noexcept;

    namespace Testing
    {
        // Called on the logger thread right before every file write (the
        // stalled-write seam). nullptr = none.
        using WriteHook = void (*)();
        void set_write_hook(WriteHook hook) noexcept;

        // Overrides kRollBytes (0 restores it).
        void set_roll_bytes(std::uint64_t bytes) noexcept;

        // Queues the per-minute report lines now (dropped + helper counters),
        // regardless of the interval; the next flush() covers them.
        void emit_reports_now() noexcept;

        // Queues a roll-up exactly like request_startup_rollup() and waits
        // (bounded) for its outcome line's text; nullopt on timeout.
        [[nodiscard]] std::optional<std::string> rollup_now(std::chrono::milliseconds timeout);

        // The OS thread id of the logger thread (0 before it started).
        [[nodiscard]] std::uint32_t logger_os_thread_id() noexcept;
    } // namespace Testing
} // namespace kaarne::AsyncLog
