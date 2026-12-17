// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Before
// this, this codebase had FIVE independent "append to .kaarne/server.log"
// helpers (LockTrace.cpp's append_lock_trace_log, main.cpp's
// write_shutdown_log, AgentSessionRegistry.cpp's write_registry_log,
// ProcessSupervisor.cpp's write_process_log, Worktree.cpp's write_reap_log)
// and only ONE of them (LockTrace's) resolved a root from the environment
// at all -- the other four were unconditionally cwd-relative. A gate/test
// process whose KAARNE_REPO_ROOT/KAARNE_PROJECT_ROOT/CLAUDE_PROJECT_DIR
// override didn't survive for its whole lifetime (every Kaarne-orchestrated
// session inherits KAARNE_PROJECT_ROOT pointed at the real project root as
// part of its own normal environment) fell straight through LockTrace's
// own chain to that inherited production value.
//
// This header is the ONE root-candidate list every one of those five
// openers now shares, so they can never drift against each other again.
//
// Every "<root>/.kaarne" below means brand_dir_under(root)
// (HomeMigration.hpp): <root>/.kaarne. log_root_candidates() itself touches
// the disk only for the CLAUDE_PROJECT_DIR marker, once per thread per value.
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne
{
    // KAARNE_HOME as an explicit
    // PRIVATE home -- the environment value when it is set non-empty AND
    // does not merely name the default home (%USERPROFILE%\.kaarne on
    // Windows, $HOME/.kaarne elsewhere -- both are checked on every OS;
    // compared lexically: separators, trailing separators and, on Windows,
    // case ignored via Platform::path_key). The Codex MCP
    // config (docs/install.md step 12, packaging/codex/config.toml.example)
    // exports KAARNE_HOME=<the default home> to every stdio Kaarne process;
    // that is not a private home. kaarne_home_dir()'s resolved default never
    // counts. Used by log_root_candidates() below and by the daemon's boot
    // sidecar backfill (HttpServer.cpp backfill_daemon_sidecars).
    [[nodiscard]] std::optional<std::string> explicit_private_kaarne_home();

    // Every root this process's shared ".kaarne/server.log" trail could
    // resolve under, most-preferred first: an explicit private KAARNE_HOME
    // (above), KAARNE_PROJECT_ROOT, KAARNE_REPO_ROOT, a KAARNE_HOME that only
    // names the default home, CLAUDE_PROJECT_DIR when it names a Kaarne source
    // checkout (ProjectRoot.hpp) -- each included only when its own env var is
    // actually set to a non-empty value. Never a git walk, never a persisted
    // config file: a candidate is either this process's own environment or
    // nothing. The log lives at
    // <root>/.kaarne/logs/recent/server.log and FreezeTrap's freeze.log /
    // dumps in <root>/.kaarne (shared_server_log_kaarne_dir) -- for the
    // KAARNE_HOME candidate that is <KAARNE_HOME>/.kaarne/...
    //
    // An explicitly set KAARNE_HOME LEADS. KAARNE_HOME is the one variable a
    // person sets on purpose to run a private/scratch Kaarne (`export
    // KAARNE_HOME=<scratch>; kaarne --detach`), while KAARNE_PROJECT_ROOT is
    // routinely INHERITED -- every Kaarne-orchestrated session carries the
    // primary checkout's root in its env. With the old order (PROJECT_ROOT,
    // REPO_ROOT, HOME, ...) a scratch-home daemon started
    // from an agent session wrote server.log and freeze.log into the
    // primary checkout's .kaarne. Only the environment variable counts:
    // kaarne_home_dir()'s default (%USERPROFILE%\.kaarne) is never a
    // candidate. The production daemon (scripts/dev/run-live-server.bat) sets
    // KAARNE_PROJECT_ROOT and never KAARNE_HOME, so its log is unchanged:
    // still exactly one candidate, <project>/.kaarne. A test that pins its
    // log root through KAARNE_PROJECT_ROOT must therefore also blank the
    // KAARNE_HOME the test harness exports (or read under the home).
    [[nodiscard]] std::vector<std::string> log_root_candidates();

    // Where the log lives now. The live
    // file is <root>/.kaarne/logs/recent/server.log -- `root` is resolved
    // exactly as before (log_root_candidates(), then the cwd) -- with its
    // rolled siblings recent/server.<n>.log, the dated archive
    // logs/<YYYY-MM-DD>.log and the presence lock logs/.writers.lock beside
    // it. A pre-existing <root>/.kaarne/server.log (the live file of the
    // earlier, pre-rotation logger) is left exactly where it is: nothing reads, writes, moves
    // or folds it any more.
    [[nodiscard]] std::filesystem::path server_log_file_under(const std::filesystem::path& root);

    // The key a caller's line carries to the logger thread: this process's
    // log_root_candidates() right now plus its absolute cwd (so a line
    // resolves against the environment and directory of the moment it was
    // logged, not of the moment the logger writes it).
    [[nodiscard]] std::string server_log_resolution_key();

    // Appends ONE line to the shared server.log -- the only way anything in
    // this codebase writes it.
    //
    // ENQUEUE ONLY. The caller records the
    // line in the freeze trap's lock-free ring, takes the event time and
    // pushes {time, pid, tid, line, root key} into AsyncLog's bounded queue
    // under one leaf mutex; it performs no file I/O and never waits for a
    // write (AsyncLog.hpp). Safe from any thread, from crash/shutdown
    // handlers and during static destruction (a line logged after the
    // process's atexit drain may be lost). Never throws.
    //
    // Format, written by the logger thread: "[YYYY-MM-DD HH:MM:SSZ pid=P
    // tid=T] <line>" + newline -- UTC, the stamp "unknown-time" if the clock
    // can't be converted; the event time, not the write time; P/T the
    // calling process and OS thread; the text stops at an embedded NUL; on
    // Windows every newline is written CR LF. Lines are written in queue
    // order, several whole lines per append-only WriteFile (POSIX: one
    // write() on O_APPEND), so lines from any thread or process never tear.
    //
    // Resolution (on the logger thread): for each `root` in the key's
    // log_root_candidates(), "<root>/.kaarne/logs/recent/server.log". The
    // FIRST candidate's directories are created if missing (an explicit
    // override always wins the log); a later candidate is used only when its
    // "<root>/.kaarne" already exists. Then the default data root
    // (default_data_root_holder, ProjectRoot.hpp: the cwd only when it is a
    // Kaarne source checkout, else the user profile), created
    // when it is the only candidate. None usable: the cwd-relative
    // "kaarne-server.log" sentinel (a plain file: no rotation, no roll-up).
    // Every candidate failed: the line is counted failed and dropped.
    void append_server_log_line(std::string_view line) noexcept;

    // Waits (bounded) until every line this process logged before the call
    // has been written. A reader in the SAME process -- a test reading its
    // own lines back -- calls this first. True when drained.
    bool flush_server_log(std::chrono::milliseconds timeout = std::chrono::seconds(10)) noexcept;

    // The live file append_server_log_line()
    // resolves to right now (same resolution, same side effects -- it creates
    // the directories and opens/closes the file once, on the CALLER's
    // thread: a startup/--stop call, never a log line), made absolute.
    // Recorded in daemon-process.json so `kaarne --stop`, run from a shell
    // whose own env may resolve a different log root, can still read the
    // stopped daemon's closing lines. Empty only when every candidate failed.
    [[nodiscard]] std::string shared_server_log_path();

    // The ".kaarne" directory that live file belongs to (<root>/.kaarne; the
    // cwd for the kaarne-server.log sentinel), absolute -- the place for
    // per-process artefacts that must survive a roll-up of logs/recent/
    // (FreezeTrap's dumps). Empty only when every candidate failed.
    [[nodiscard]] std::string shared_server_log_kaarne_dir();

    // The preferred ".kaarne" directory of the live log, absolute.
    // Creates nothing and opens nothing (a hang watchdog's minidumps go there).
    [[nodiscard]] std::filesystem::path log_kaarne_dir_now();

    // <log_kaarne_dir_now()>/crash.log. The crash handler's fopen failing on a
    // directory that does not exist yet falls through to its own relative chain.
    // main.cpp captures it at startup: a crash handler must not resolve anything.
    [[nodiscard]] std::filesystem::path crash_log_path_now();

    namespace LogPathDetail
    {
        // One place a line may go, most-preferred first.
        struct Candidate
        {
            std::filesystem::path kaarne_dir; // "<root>/.kaarne"
            bool create = false;             // create it (and logs/recent) when missing; else usable only if it exists
        };
        struct Resolution
        {
            std::vector<Candidate> candidates;
            std::filesystem::path last_resort; // "<cwd>/kaarne-server.log"
        };
        [[nodiscard]] Resolution resolve(std::string_view key);

        [[nodiscard]] std::filesystem::path logs_dir(const std::filesystem::path& kaarne_dir);    // <kaarne>/logs
        [[nodiscard]] std::filesystem::path recent_dir(const std::filesystem::path& kaarne_dir);  // <kaarne>/logs/recent
        [[nodiscard]] std::filesystem::path recent_log(const std::filesystem::path& kaarne_dir);  // <kaarne>/logs/recent/server.log
        [[nodiscard]] std::filesystem::path writers_lock(const std::filesystem::path& kaarne_dir); // <kaarne>/logs/.writers.lock

        // Creates logs/recent under `c.kaarne_dir` per the candidate's rule;
        // false when the candidate is not usable. Errors are swallowed.
        bool prepare(const Candidate& c);
    } // namespace LogPathDetail
} // namespace kaarne
