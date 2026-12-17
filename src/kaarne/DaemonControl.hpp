// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The only other way to
// run the http daemon is in a console window (scripts/dev/run-live-server.bat's
// `start /min cmd /c kaarne.exe`), and closing that window -- or a Windows
// Terminal/conhost crash -- sends CTRL_CLOSE, which kills the daemon and,
// through their stdin pipes, every agent session it runs.
// This module is the three pieces that
// take the window out of the daemon's life:
//
//   `kaarne --detach [--port N]`  relaunches this same exe as
//       `--detached-child [--port N]` with CREATE_NO_WINDOW |
//       CREATE_NEW_PROCESS_GROUP (deliberately NOT DETACHED_PROCESS: the
//       child keeps a hidden console of its own, so CTRL_LOGOFF/
//       CTRL_SHUTDOWN still reach main.cpp's on_console_ctrl and get logged
//       with their reason), stdout/stderr appended to
//       <kaarne_home_dir()>/daemon-stdout.log, no console handle inherited.
//       Waits for the child to serve /api/status, prints pid + port, exits.
//   `kaarne --stop [--port N]`    sets the named event the daemon waits on
//       (stop_event_name), which feeds the same reason-attributed stop
//       path the console-ctrl handler uses (reason=stop-command), waits
//       for the daemon process to exit and prints its closing lines.
//   daemon-process.json          <kaarne_home_dir()>/daemon-process.json,
//       written by every http daemon once it has bound its port, removed
//       on its way out: which pid serves which port, so --detach can refuse
//       a second daemon on a port that is already served and --stop knows
//       whose exit to wait for. NOT "daemon.json": that name is already the MCP sidecar
//       `<dir>/.kaarne/daemon.json` (KaarneInitMcpJson.cpp, daemon_url +
//       token), and for a session rooted at the user profile that is
//       exactly kaarne_home_dir()/daemon.json -- the two would overwrite
//       each other.
//
// Never a Job Object for the daemon: --detach even tries to break the
// child out of any job the launching shell is in (see run_detach).
//
// The same three commands on POSIX, through Platform::Daemon.
// The Windows arm above is unchanged.
//   singleton   flock(LOCK_EX|LOCK_NB) on <instance_lock_dir()>/daemon-<port>.lock
//               (model host: model-host-<home key>.lock), the file holding the
//               owner's identity {pid, startToken, home, kind, key} -- believed
//               only while the lock is held (singleton_holder). It is also how
//               --stop learns whose KAARNE_HOME a port's daemon serves (the
//               Windows arm publishes that as a named section).
//   --detach    Platform::spawn_daemon (fork, setsid, fork; stdout/stderr
//               appended to daemon-stdout.log), then the same wait for
//               /api/status. No death witness off Windows (systemd/journald
//               is the record there).
//   --stop      SIGTERM through Platform::signal_process -- pid AND start
//               token, never a bare pid -- to the singleton holder (and the
//               record's daemon on that port), after the same KAARNE_HOME
//               authority check; the daemon's SIGTERM handler runs the
//               same drain as a Windows stop command. Never kills. No stop
//               ticket: a SIGTERM is a SIGTERM (systemd sends the same one),
//               so the authority check is the CLI's, and every --stop is in
//               daemon-control.log.
// --restart and the death witness stay Windows-only.

#include "kaarne/HomeMigration.hpp"
#include "kaarne/Platform/Daemon.hpp" // The POSIX flock singleton
#include "kaarne/Platform/NamedText.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::DaemonControl
{
    struct ControlTarget; // Defined below (a process kind + its key)

    // The flag names, spelled once.
    inline constexpr const char* kDetachFlag = "--detach";
    inline constexpr const char* kDetachedChildFlag = "--detached-child";
    inline constexpr const char* kStopFlag = "--stop";

    // Exit codes run_detach/run_stop use beyond 0 (done) and 1 (failed):
    // 2 = usage error (same as main.cpp's unknown-flag path),
    // 3 = --stop: no daemon serves that port (nothing to stop -- a deploy
    //     script treats this like success); a daemon that lost the port
    //     singleton (kExitSingleton below). --detach no longer returns it:
    //     "already running" is exit 0 (idempotent).
    inline constexpr int kExitUsage = 2;
    inline constexpr int kExitAlreadyRunningOrNothingToStop = 3;

    // ---------------------------------------------------------------
    // STOP GUARD: a
    // running Kaarne's port must not be stoppable from another KAARNE_HOME or
    // by an agent session. Without the guard, `--stop` sets the named event of a
    // port with no check at all, and a scratch script whose $PORT was the
    // inherited production port (8779) could take production down.
    //   * STOP AUTHORITY (CLI): --stop / --restart signal a port only when
    //     the port's daemon belongs to THIS process's KAARNE_HOME -- the home
    //     the daemon publishes (daemon_home_mapping_name) equals ours, or,
    //     for a daemon that publishes none (an older build), our own
    //     daemon-process.json names it (pid + creation time, and it is the
    //     port's listener). Anything else is REFUSED: exit kExitRefused, a
    //     "refused" line in our daemon-control.log, nothing signalled.
    //     `--force` is the one override (logged "forced").
    //   * STOP TICKET (daemon): the event alone no longer stops a daemon. It
    //     stops only if <its own home>/daemon-stop-ticket-<port>.json is
    //     fresh (kStopTicketMaxAgeMs); the CLI writes the ticket right before
    //     it sets the event. No ticket / a stale one: "stop-event ignored:
    //     no stop ticket in <home>", and the daemon keeps running. --force
    //     writes the ticket into the home the daemon publishes.
    // `--detach` never stops anything (already running = exit 0), so it has
    // no stop to authorize; the kill-guard hook keeps agent sessions off the
    // production port for all three flags.
    // ---------------------------------------------------------------
    inline constexpr int kExitRefused = 5;
    inline constexpr const char* kForceFlag = "--force";
    inline constexpr long long kStopTicketMaxAgeMs = 10000;
    inline constexpr long long kStopTicketMaxFutureMs = 2000; // clock skew tolerance between the two processes

    struct StopOptions
    {
        std::optional<int> port;
        bool force = false;
    };
    // `rest` = everything after --stop: `--port N` and `--force`, any order.
    // Sets `error` on an unknown token or a missing/invalid port number.
    [[nodiscard]] StopOptions parse_stop_options(const std::vector<std::string>& rest, std::string& error);

    struct StopTicket
    {
        int port = 0;
        std::uint32_t by_pid = 0;
        long long at_ms = 0; // system_clock milliseconds since the epoch
        bool forced = false;
    };
    // <home>/daemon-stop-ticket-<port>.json
    [[nodiscard]] std::filesystem::path stop_ticket_path(const std::filesystem::path& home, int port);
    // Atomic (sibling .tmp, then replace). Creates `home` if needed.
    [[nodiscard]] bool write_stop_ticket(const std::filesystem::path& home, const StopTicket& ticket);

    enum class TicketCheck
    {
        accepted,
        missing,
        stale,
        malformed,
    };
    // The daemon side: reads and DELETES <home>'s ticket for `port` (a ticket
    // is good for one stop). accepted = it names `port` and was written at
    // most kStopTicketMaxAgeMs before `now_ms` (and at most
    // kStopTicketMaxFutureMs after it). `detail` gets the log text:
    // "no stop ticket in <home>", "stale stop ticket in <home> (age Nms)", ...
    [[nodiscard]] TicketCheck consume_stop_ticket(const std::filesystem::path& home, int port, long long now_ms, std::string& detail);
    [[nodiscard]] long long system_now_ms();

    // "Kaarne-daemon-home-<port>": the Platform::NamedText (Windows: the named
    // section `Local\Kaarne-daemon-home-<port>`) the daemon that owns the port
    // publishes while its stop listener runs, holding its KAARNE_HOME (UTF-8).
    // How --stop tells whose daemon a port is.
    [[nodiscard]] std::string daemon_home_mapping_name(int port);
    // The home the port's daemon publishes, nullopt when none does (no
    // daemon, an older build, off Windows).
    [[nodiscard]] std::optional<std::filesystem::path> published_daemon_home(int port);
    // Same directory, compared canonically (case-insensitive on Windows,
    // trailing separators ignored).
    [[nodiscard]] bool same_home(const std::filesystem::path& a, const std::filesystem::path& b);

    // `args` as given to the --detach parent (args[0] may be anything; every
    // "--detach" token is dropped), with kDetachedChildFlag prepended so it
    // is what main.cpp's args[0] dispatch sees in the child. Pure.
    [[nodiscard]] std::vector<std::string> detached_child_args(const std::vector<std::string>& args);

    // One argument quoted for a CreateProcessW command line, following the
    // MSVC CRT's own parsing rules (backslashes only special before a
    // quote). Pure.
    [[nodiscard]] std::wstring quote_windows_arg(const std::wstring& arg);

    // `Local\Kaarne-daemon-stop-<port>`. Local\ = this logon session only.
    [[nodiscard]] std::wstring stop_event_name(int port);

    // What the daemon's `daemon-control ... stop_event=` server.log line names:
    // Windows the stop event above (UTF-8, byte-identical to the earlier spelling);
    // POSIX "SIGTERM" (--stop signals the process by identity).
    [[nodiscard]] std::string stop_channel_name(int port);

    // Parses the optional `--port N` tail every one of the three flags
    // accepts. `rest` is everything after the flag itself. Returns the
    // port (nullopt when absent) or sets `error` (and returns nullopt) on
    // anything else -- an unknown token, a missing/invalid number.
    [[nodiscard]] std::optional<int> parse_port_option(const std::vector<std::string>& rest, std::string& error);

    // A 1..65535 port from KAARNE_HTTP_PORT, else nullopt.
    [[nodiscard]] std::optional<int> port_from_env();

    // The daemon's port is a `--port N` argument for a `--detach --port N` child, but every
    // "am I the http daemon" read (Storage::current_transport(), Server::create's dashboard duties: periodic backup,
    // worktree reap, freeze trap) goes through the HTTP_PORT variable. A child launched with the argument alone logged
    // `transport=stdio` and skipped those duties. Makes THIS process's HTTP_PORT say `port` (new spelling, which wins over
    // the old one); false and untouched when it already does. Call it once, from main, before `Server::create`: no Kaarne thread reads
    // the environment before that. On Windows no thread of ours exists yet; on POSIX `install_termination_handlers` has already started a
    // signal-watcher thread, but it only blocks on its pipe and reads the environment (path lookup for the shutdown log) after a
    // signal arrives, so the call is safe unless a signal lands in the instant between that thread's start and this call.
    bool adopt_port_env(int port);

    struct DaemonRecord
    {
        std::uint32_t pid = 0;
        int port = 0;
        // GetProcessTimes' creation time (FILETIME as one 64-bit value) --
        // the identity check that keeps a reused pid from ever being
        // mistaken for the daemon that wrote this record.
        std::uint64_t creation_time = 0;
        std::string bind;
        std::string exe;
        std::string server_log;
        std::string stdout_log; // empty for a foreground (non-detached) daemon
        bool detached = false;
        std::string started_at; // UTC, "YYYY-MM-DDTHH:MM:SSZ"

        // How the daemon
        // was launched, so `--restart` can relaunch it the same way from a
        // process (the desktop shell) whose own environment differs. Only
        // the names in launch_env_names(), never a secret-named one
        // (is_secret_env_name). `has_launch_context` false = a record from
        // an older build: --restart then inherits its own env and says so.
        bool has_launch_context = false;
        std::string cwd;
        std::vector<std::pair<std::string, std::string>> launch_env; // name -> value, only names that were set
    };

    // The non-secret configuration variables a daemon reads that decide
    // WHICH database, web root, bind and home it serves.
    [[nodiscard]] const std::vector<std::string>& launch_env_names();
    // True for a name that may carry a credential (TOKEN, PASSWORD, SECRET,
    // KEY, DSN, CREDENTIAL anywhere in it, case-insensitive). Such a name
    // is never recorded, even if it were added to launch_env_names().
    [[nodiscard]] bool is_secret_env_name(const std::string& name);
    // Fills record.cwd / launch_env from this process and sets
    // has_launch_context.
    void capture_launch_context(DaemonRecord& record);

    // A record stores the new spelling of each launch_env_names() entry; one written by an older daemon holds
    // the old one. What `record` says for `name`: the new spelling's value, else the old one's.
    [[nodiscard]] std::optional<std::string> launch_env_value(const DaemonRecord& record, const std::string& name);
    // Makes this process's launch_env_names() exactly what `record` says: both spellings of every name are removed, then the
    // recorded ones are set in the new spelling, so nothing inherited from a restarting shell can win over the record. This
    // process's own reads (its home, its port) follow the record too. Single CLI thread only.
    void replay_launch_env(const DaemonRecord& record);

    // <kaarne_home_dir()>/daemon-process.json and <kaarne_home_dir()>/daemon-stdout.log.
    [[nodiscard]] std::filesystem::path daemon_record_path();
    [[nodiscard]] std::filesystem::path daemon_stdout_log_path();

    // Tolerant: a missing, unreadable or malformed file is nullopt.
    [[nodiscard]] std::optional<DaemonRecord> read_daemon_record(const std::filesystem::path& path);
    // Atomic (write a sibling .tmp, then replace). Creates the parent dir.
    [[nodiscard]] bool write_daemon_record(const std::filesystem::path& path, const DaemonRecord& record);
    // Removes `path` only if it still names (pid, creation_time) -- a
    // successor daemon's record is never deleted by its predecessor.
    bool remove_daemon_record_if_owned(const std::filesystem::path& path, std::uint32_t pid, std::uint64_t creation_time);

    // True when `record.pid` is a running process whose creation time is
    // `record.creation_time` (the same process that wrote the record).
    [[nodiscard]] bool record_process_is_live(const DaemonRecord& record);

    // This process's own creation time, in the same form DaemonRecord
    // stores (0 off Windows / on failure).
    [[nodiscard]] std::uint64_t current_process_creation_time();

    // The daemon side of --stop: creates the named event for `port` and
    // runs one thread that waits on it. When the event is set, calls
    // `on_stop_command` once (on that thread) and exits. stop() (also run
    // by the destructor) ends the thread without calling it. Owns nothing
    // but its two event handles -- no Server lock, no registry.
    class StopCommandListener
    {
    public:
        StopCommandListener() = default;
        StopCommandListener(const StopCommandListener&) = delete;
        StopCommandListener& operator=(const StopCommandListener&) = delete;
        ~StopCommandListener();

        // Returns an empty string on success, else what failed (the daemon
        // logs it and keeps running: a daemon that cannot be --stop'ped is
        // still better than no daemon). `note` receives a detail worth
        // logging on success too (e.g. the event already existed).
        // `on_stop_command` runs only for a set event
        // that comes with a fresh stop ticket in this process's own
        // KAARNE_HOME (consume_stop_ticket); any other set is logged
        // ("stop-event ignored: ..." -- to <home>'s daemon-control.log and to
        // `on_ignored` when given), the event is reset, and the waiter keeps
        // waiting. start() also publishes the home (daemon_home_mapping_name).
        [[nodiscard]] std::string start(int port, std::function<void()> on_stop_command, std::string& note,
            std::function<void(const std::string&)> on_ignored = {});
        // The same rules for any kind -- `target`'s event name,
        // its ticket in `home`. Publishes the home only for an http_daemon
        // target (the port version is exactly this with that target).
        [[nodiscard]] std::string start(const ControlTarget& target, const std::filesystem::path& home,
            std::function<void()> on_stop_command, std::string& note, std::function<void(const std::string&)> on_ignored = {});
        void stop();

    private:
        void* stop_event_ = nullptr; // HANDLE
        void* quit_event_ = nullptr; // HANDLE
        std::optional<Platform::NamedText> home_text_; // The published KAARNE_HOME
        std::thread waiter_;
    };

    // ---------------------------------------------------------------
    // Two `--detached-child` daemons could serve 127.0.0.1:8779 at the same time: httplib's default
    // listener option is SO_REUSEADDR, and on Windows two SO_REUSEADDR
    // listeners on one address BOTH bind. daemon-process.json only made
    // the second one skip writing the record. Requests were split between
    // two registries, and every daemon-proxy token was valid on only one
    // of the two processes. What prevents that now:
    //   * PortSingleton -- `Local\Kaarne-daemon-<port>`, taken by every
    //     http daemon (main.cpp's run_http_daemon) before it opens the
    //     database. The loser logs singleton_exit_line and exits
    //     kExitSingleton, with `stopped transport=http reason=singleton`.
    //   * HttpServer.cpp's listener uses SO_EXCLUSIVEADDRUSE, so even a
    //     process that never takes the singleton (an older build) cannot
    //     bind the port a second time.
    // daemon-process.json stays advisory: it says WHICH pid, never
    // WHETHER.
    // ---------------------------------------------------------------

    // Exit code of a daemon that lost the singleton race. Same value as
    // --detach's "already running", which is how a --detach parent tells
    // "my child lost a concurrent race" apart from a crash.
    inline constexpr int kExitSingleton = 3;

    // `Local\Kaarne-daemon-<port>` (this logon session only, per port;
    // distinct from stop_event_name's `Kaarne-daemon-stop-<port>`).
    [[nodiscard]] std::wstring singleton_mutex_name(int port);

    // One http daemon per port. Ownership is decided by
    // WaitForSingleObject(0) on the named mutex (WAIT_OBJECT_0, or
    // WAIT_ABANDONED from a crashed predecessor, means ours), NOT by
    // CreateMutex's ERROR_ALREADY_EXISTS: a handle that a --detach probe
    // or a dead predecessor left open is not an owner. A Win32 mutex
    // belongs to the THREAD that acquired it, so acquire() and release()
    // must run on the same thread (main.cpp's main thread does both).
    class PortSingleton
    {
    public:
        enum class State
        {
            acquired,
            held_elsewhere,
            error,
        };

        PortSingleton() = default;
        PortSingleton(const PortSingleton&) = delete;
        PortSingleton& operator=(const PortSingleton&) = delete;
        ~PortSingleton();

        // `error` is set only for State::error.
        [[nodiscard]] State acquire(int port, std::string& error);
        // The same, under `target`'s own mutex name.
        [[nodiscard]] State acquire(const ControlTarget& target, std::string& error);
        void release();
        [[nodiscard]] bool owned() const { return owned_; }

    private:
        void* mutex_ = nullptr; // HANDLE
        bool owned_ = false;
        Platform::InstanceLock lock_; // the POSIX flock singleton (unused on Windows)
    };

    // True when another thread or process currently OWNS the port's
    // singleton. Never leaves it owned: if the probe itself acquired it
    // (nobody owned it), it releases it before returning.
    [[nodiscard]] bool singleton_held_elsewhere(int port);

    // The pids with a TCP socket LISTENING on `port` (IPv4 and IPv6, any
    // local address), deduplicated and ascending. Empty on failure / off
    // Windows. Read-only (GetExtendedTcpTable); used to NAME processes,
    // never to act on one by itself.
    [[nodiscard]] std::vector<std::uint32_t> listening_pids(int port);

    // Best-known pid of the daemon that serves `port`, ignoring
    // `exclude_pid` (the caller): daemon-process.json when it names a live
    // process on that port, else the first pid listening on the port.
    // nullopt if neither exists, e.g. the owner holds the singleton but has
    // not bound yet.
    [[nodiscard]] std::optional<std::uint32_t> port_owner_pid(int port, std::uint32_t exclude_pid);

    // `daemon-singleton: another daemon owns port <port> (pid <N|unknown>) — exiting`
    [[nodiscard]] std::string singleton_exit_line(int port, std::optional<std::uint32_t> owner_pid);

    // One GET /api/version (public, no token, no DB). `answered` = an HTTP
    // 200 whose JSON has a "version" key (a Kaarne daemon, not merely
    // something listening); `pid` = its "pid" field (absent from builds
    // older builds).
    struct VersionProbe
    {
        bool answered = false;
        std::optional<std::uint32_t> pid;
    };
    [[nodiscard]] VersionProbe probe_version(const std::string& host, int port, int timeout_seconds);

    // Consequence scope (7): the startup identity self-check. Each daemon
    // mints its own internal daemon-proxy token. If two processes answer
    // on one port, a token minted by one reaches the other about half the
    // time and gets a 401. `probes` fresh-connection GET /api/version
    // calls (keep-alive off, so each is a new accept) show whether EVERY
    // answer comes from `own_pid`.
    struct IdentitySelfCheck
    {
        int probes = 0;
        int answered = 0;
        int own = 0;
        std::vector<std::uint32_t> foreign_pids; // deduplicated, ascending
        int foreign_without_pid = 0; // answered with no "pid" field: an older build, so not us
    };
    [[nodiscard]] IdentitySelfCheck identity_self_check(
        const std::string& host, int port, std::uint32_t own_pid, int probes, const std::function<bool()>& should_stop = {});
    // `daemon-identity self-check ok ...` or `daemon-identity self-check
    // MISMATCH ...` naming the foreign pid(s) and the daemon-proxy-token
    // consequence.
    [[nodiscard]] std::string identity_self_check_line(const IdentitySelfCheck& result, const std::string& bind, std::uint32_t own_pid);

    // `kaarne --detach [--port N]` / `kaarne --stop [--port N]`. `args` is the
    // full argument vector (args[0] is the flag itself). Output goes to
    // stdout/stderr; nothing here writes server.log except through the
    // daemon it starts or stops.
    [[nodiscard]] int run_detach(const std::vector<std::string>& args);
    [[nodiscard]] int run_stop(const std::vector<std::string>& args);

    // ---------------------------------------------------------------
    // `--stop` never
    // kills, so a frozen daemon (one that cannot honour the stop event)
    // survives it, and `--detach` then reports "already running".
    // `kaarne --restart [--port N] [--force-after S] [--json]`:
    //   1. resolves the targets exactly as --stop does (handles opened
    //      BEFORE anything is sent), logs restart-requested;
    //   2. sets the stop event and waits. The daemon counts as
    //      PROGRESSING while its server.log keeps changing or /api/version
    //      answers, and as STUCK once neither happened for `stuck_ms`;
    //   3. once the stop budget is spent and it is stuck -- or at the hard
    //      cap whatever it does -- TerminateProcess on the record's own,
    //      creation-time-verified, same-image handle (never by name, never
    //      a pid the record does not name);
    //   4. waits for the port to have no listener and the singleton to be
    //      free, then runs the --detach logic with the record's launch
    //      context.
    // Exit: 0 a daemon serves the port again; 1 the stop part worked but
    // the new daemon did not start; 2 usage / not Windows; 4 the old daemon
    // is still there (not killable, kill failed, port not freed) -- nothing
    // was started.
    // ---------------------------------------------------------------
    inline constexpr const char* kRestartFlag = "--restart";
    inline constexpr int kExitOldDaemonStillThere = 4;
    // The exit code a kill-fallback leaves on the old daemon on Windows: the
    // kill is Platform::ProcessHandle::terminate (TerminateProcess(h, 1)).
    inline constexpr unsigned kKillFallbackExitCode = 1;

    struct RestartOptions
    {
        std::optional<int> port;
        std::optional<int> force_after_seconds;
        bool json = false;
        bool force = false; // Skip the stop-authority check (logged "forced")
    };
    // `rest` = everything after --restart. Any order. Sets `error` on an
    // unknown token or a bad number (--force-after: 1..600 seconds).
    [[nodiscard]] RestartOptions parse_restart_options(const std::vector<std::string>& rest, std::string& error);

    struct RestartBudgets
    {
        long long stop_budget_ms = 30000; // --force-after S
        long long stuck_ms = 10000;
        long long hard_cap_ms = 90000; // max(90 s, S)
        long long port_free_ms = 10000;
    };
    // The defaults, --force-after applied, then the test seams
    // KAARNE_RESTART_STOP_BUDGET_MS / _STUCK_MS / _HARD_CAP_MS /
    // _PORT_FREE_MS (positive integers; tests only, not an operator knob).
    [[nodiscard]] RestartBudgets restart_budgets(std::optional<int> force_after_seconds);

    enum class RestartStep
    {
        wait,
        kill_stuck,
        kill_hard_cap,
    };
    // `elapsed_ms` since the stop was sent, `quiet_ms` since the last sign
    // of progress (or since the stop, if none). Pure.
    [[nodiscard]] RestartStep restart_step(long long elapsed_ms, long long quiet_ms, const RestartBudgets& budgets);

    [[nodiscard]] int run_restart(const std::vector<std::string>& args);

    // ---------------------------------------------------------------
    // Model host process: the same detach / stop / singleton machinery, parameterised
    // by KIND, so `kaarne model-host run --detach` and `kaarne model-host stop`
    // are started and stopped like the daemon without a second copy of the
    // Win32 code. A ControlTarget names one controllable process:
    //   http_daemon  key = the port ("8779"). Every name below is EXACTLY
    //                the one the port functions above use (they delegate
    //                here), so nothing about the http daemon changes.
    //   model_host   key = home_key(KAARNE_HOME): one model host per home.
    //                Its own named objects (Local\Kaarne-model-host-<key>,
    //                Local\Kaarne-model-host-stop-<key>), its own record
    //                (model-host-process.json), stdout log
    //                (model-host-stdout.log) and stop ticket
    //                (model-host-stop-ticket.json) in that home. A stop is
    //                addressed by the home itself, so another KAARNE_HOME
    //                cannot even name it; the ticket is still required.
    // Off Windows: the singleton is the flock'd lock file
    // (singleton_lock_path), detach is Platform::spawn_daemon and stop is a
    // SIGTERM to the identity the lock and the record name.
    // ---------------------------------------------------------------
    enum class ProcessKind
    {
        http_daemon,
        model_host,
    };

    struct ControlTarget
    {
        ProcessKind kind = ProcessKind::http_daemon;
        std::string key;
    };

    [[nodiscard]] ControlTarget http_daemon_target(int port);
    [[nodiscard]] ControlTarget model_host_target(const std::filesystem::path& home);

    // 16 lowercase hex digits: FNV-1a 64 of the home's canonical form (the
    // same normalisation same_home uses, ASCII-lowercased: Windows paths are
    // case-insensitive, and off Windows the named objects it keys do not
    // exist). Two spellings of one directory give one key. Pure apart from
    // weakly_canonical.
    [[nodiscard]] std::string home_key(const std::filesystem::path& home);

    [[nodiscard]] std::wstring stop_event_name(const ControlTarget& target);
    [[nodiscard]] std::wstring singleton_mutex_name(const ControlTarget& target);
    // <home>/daemon-process.json | <home>/model-host-process.json
    [[nodiscard]] std::filesystem::path record_path(ProcessKind kind, const std::filesystem::path& home);
    // <home>/daemon-stdout.log | <home>/model-host-stdout.log
    [[nodiscard]] std::filesystem::path stdout_log_path(ProcessKind kind, const std::filesystem::path& home);
    // <home>/daemon-stop-ticket-<port>.json | <home>/model-host-stop-ticket.json
    [[nodiscard]] std::filesystem::path stop_ticket_path(const ControlTarget& target, const std::filesystem::path& home);
    [[nodiscard]] bool write_stop_ticket(const ControlTarget& target, const std::filesystem::path& home, const StopTicket& ticket);
    // The port overload's rules; a model-host ticket carries port 0.
    [[nodiscard]] TicketCheck consume_stop_ticket(
        const ControlTarget& target, const std::filesystem::path& home, long long now_ms, std::string& detail);

    [[nodiscard]] bool singleton_held_elsewhere(const ControlTarget& target);

    // The POSIX singleton's lock file for `target`
    // (<instance_lock_dir()>/daemon-<port>.lock | model-host-<key>.lock); an
    // error on Windows, or when no private lock directory can be had.
    [[nodiscard]] std::expected<std::filesystem::path, std::string> singleton_lock_path(const ControlTarget& target);
    // The identity text the holder writes into it (JSON: pid, startToken,
    // home, kind, key). Pure.
    [[nodiscard]] std::string singleton_identity_text(
        const ControlTarget& target, std::uint32_t pid, std::uint64_t start_token, const std::filesystem::path& home);
    struct SingletonHolder
    {
        std::uint32_t pid = 0;         // 0 = held, identity not readable (yet)
        std::uint64_t start_token = 0; // Platform start token of `pid`
        std::filesystem::path home;    // the KAARNE_HOME it serves (empty when unreadable)
    };
    // Who holds `target`'s singleton right now; nullopt when nobody does, and
    // always on Windows (the named mutex carries no identity). Read-only.
    [[nodiscard]] std::optional<SingletonHolder> singleton_holder(const ControlTarget& target);
    [[nodiscard]] std::optional<SingletonHolder> parse_singleton_identity(const std::string& text);

    // PortSingleton::acquire(const ControlTarget&, ...) and
    // StopCommandListener::start(const ControlTarget&, ...) are the kind
    // overloads of the singleton and the stop listener (declared with
    // their classes above); the port versions delegate to them.

    // `run --detach` for a non-http kind. Already running (the record names
    // a live process, or the singleton is held) = exit 0, nothing started.
    // Otherwise launches this exe with `child_args` exactly the way
    // --detach launches the daemon (launch_detached_child), stdout/stderr
    // appended to `stdout_log`, and waits up to `ready_budget` for `record`
    // to name the child's pid. A child that exits with kExitSingleton lost a
    // concurrent start: already running.
    struct DetachRequest
    {
        ControlTarget target;
        std::vector<std::string> child_args;
        std::filesystem::path record;
        std::filesystem::path stdout_log;
        std::string label; // console message prefix, e.g. Brand::brand_command("model-host run --detach")
        std::string log_label; // what the log header carries; empty = `label` (the brand spelling, no program parses it)
        std::string what;  // "model host"
        std::string stop_hint; // printed as "stop it with: <stop_hint>"
        std::chrono::milliseconds ready_budget{60000};
    };
    struct DetachOutcome
    {
        int exit_code = 1;
        std::optional<std::uint32_t> pid;
        bool already_running = false;
    };
    [[nodiscard]] DetachOutcome detach_process(const DetachRequest& request, std::ostream& out, std::ostream& err);

    // `stop` for a non-http kind: pins the process `record` names (pid +
    // creation time) BEFORE anything is sent, writes the target's stop
    // ticket into `home`, sets its stop event and waits up to
    // `exit_budget_ms` for that process to exit. Never kills. Exit: 0
    // stopped; kExitAlreadyRunningOrNothingToStop no such process / no stop
    // event; 1 it did not exit in time, or no stop event while the record
    // names a live process. Logged to <home>'s daemon-control.log.
    struct StopRequest
    {
        ControlTarget target;
        std::filesystem::path home;
        std::filesystem::path record;
        std::string label; // console message prefix, e.g. Brand::brand_command("model-host stop")
        std::string log_label; // what StopLog records; empty = `label` (the brand spelling, no program parses it)
        std::string what;  // "model host"
        long long exit_budget_ms = 30000;
    };
    [[nodiscard]] int stop_process(const StopRequest& request, std::ostream& out, std::ostream& err);

    // ---------------------------------------------------------------
    // Daemon death witness. Something outside Kaarne has ended the daemon's whole process tree
    // with TerminateProcess and left no record anywhere: the daemon cannot
    // log its own TerminateProcess, and its children die with it.
    //
    // `kaarne --detach`, once its daemon serves /api/status, starts a second
    // detached process `kaarne.exe --witness-daemon <pid> <creationTime>`
    // through the same launch_detached_child, then exits. The witness's
    // parent is the launcher, NOT the daemon, so a tree kill rooted at the
    // daemon (Task Manager "End process tree", taskkill /T, a parent-pid
    // walk) does not reach it.
    //
    // The witness:
    //   * exits at once (`daemon-witness-not-watching ... reason=already-watched`)
    //     when <home>/daemon-witness-<pid>.json already names a live witness
    //     (by its own pid + start token) of this same daemon: at most one
    //     death block per daemon. Two witnesses started in the same instant
    //     could both pass; --detach starts exactly one;
    //   * opens the daemon through Platform::ProcessWatch -- SYNCHRONIZE |
    //     PROCESS_QUERY_LIMITED_INFORMATION, nothing that can signal -- only
    //     when its creation time equals <creationTime>. A pid alone is never
    //     trusted, and an image name is never used. If the handle cannot be
    //     opened, or the creation time differs, it appends one
    //     `daemon-witness-not-watching` line and exits 1;
    //   * writes <home>/daemon-witness-<pid>.json (its own pid + start
    //     token) for `kaarne doctor`;
    //   * appends `daemon-witness-started ...` and then waits on the handle,
    //     with no timeout (the ticks below run on a second
    //     thread, so the death is seen at once, never behind a tick);
    //   * when the daemon ends, appends at once
    //       daemon-ended exitCode=<n> at <utc exit time, ms> pid=<pid> created=<utc>
    //         exitCodeHex=0x<n> stopRequestSeen=yes|no witnessPid=<own pid>
    //     (exitCode 1 = TerminateProcess(h,1): taskkill /F, Task Manager or
    //     a Kaarne kill fallback; 0 = a clean exit; stopRequestSeen = a
    //     stop-requested / restart-requested line naming this pid was
    //     appended to the log while the witness watched);
    //   * then watches the process table for census_window (30 s) and
    //     appends ONE census block: every process whose creation time lies
    //     in [death - census_lookback, death + census_window], with pid,
    //     parent pid, creation time, signed offset from the death, parent
    //     image and image. A taskkill.exe / Taskmgr.exe started for the
    //     kill was created BEFORE the death, which is why the census also
    //     covers the 30 s before it. No command lines (they can carry
    //     secrets). At most max_census_entries entries -- those created
    //     closest to the death -- and the rest are counted (omitted=N);
    //   * removes its record and exits 0. It never stops, signals or kills
    //     any process: everything it does is a read.
    // The census only sees processes still alive after the death, so a
    // killer that lives a few hundred ms is invisible to it. While the
    // daemon lives the witness therefore ticks once per ring_interval (1 s):
    //   * one Toolhelp snapshot (pid, parent pid, exe name; never a command
    //     line) folded into an in-memory ring of the last ring_span (60 s):
    //     each distinct process (pid + creation time) with the first and
    //     last sample it was seen in. Bounded: identities older than the
    //     span are dropped, at most max_ring_identities are held;
    //   * one read of the daemon's PARENT pid number (taken from the
    //     snapshot at the start; with the parent-pid pin that number is pinned).
    //     Whenever a process other than the parent holds it
    //     (parent_number_reused) it appends, once per holder,
    //       daemon-parent-pid-reused pid=<n> image=<exe> created=<utc ms>
    //         chain=<pid>:<exe>><ppid>:<exe>>...>:dead|:stale|:system
    //         daemonPid=<pid> parentCreated=<utc ms|unknown> witnessPid=<own>
    //     -- this line is the alarm that the pin failed.
    //   A tick that throws ends the ticking (the witness keeps watching the
    //   daemon) and appends
    //     daemon-witness-sampler-stopped pid=<pid> error=<what> witnessPid=<own>
    // At the death the witness snapshots at once (the dt~0 sample: a killer
    // still finishing is in it; the wait runs at raised thread priority so
    // the sample is not queued behind normal-priority load), writes
    // daemon-ended, then the ring:
    //   daemon-ended-ring pid=<pid> exitAt=<utc> samples=<n> from=<dt>
    //     lastSample=<dt of the death sample> ...
    //     sampleCostMsAvg=<ms> sampleCostMsMax=<ms>
    //     ring pid=<p> ppid=<pp> created=<utc> dt=<created - death>
    //       seen=<first>..<last> image=<exe>        (dt and seen in signed s)
    //     (seen=<=<from>..<last>: first seen before the ring's oldest
    //     sample, which is all the ring still holds)
    //   daemon-ended-ring-end pid=<pid>
    // processes that came or went inside the span first, then the steady
    // ones, at most max_ring_entries; then the census as before.
    // Log appends are one WriteFile each on a FILE_APPEND_DATA handle, so a
    // concurrent --stop's own lines are never overwritten.
    // The log is daemon_control_log_path(): KAARNE_DAEMON_CONTROL_LOG, else
    // <KAARNE_HOME>/daemon-control.log. KAARNE_WITNESS_CENSUS_MS (1..30000)
    // shortens the census window; it is a test seam, not an operator knob.
    // Off Windows, run_witness appends "witness not supported on this
    // platform" and exits kExitUsage. --detach is Windows-only and never
    // starts one there.
    // ---------------------------------------------------------------
    inline constexpr const char* kWitnessFlag = "--witness-daemon";

    // {kWitnessFlag, "<pid>", "<creationTime>"}: what --detach launches. Pure.
    [[nodiscard]] std::vector<std::string> witness_child_args(std::uint32_t daemon_pid, std::uint64_t daemon_creation_time);

    struct WitnessOptions
    {
        std::uint32_t daemon_pid = 0;
        std::uint64_t daemon_creation_time = 0; // Platform start token (Windows: the creation FILETIME)
        std::filesystem::path log_path;          // daemon-control.log
        std::filesystem::path record_dir;        // where daemon-witness-<pid>.json goes; empty = no record
        std::chrono::milliseconds census_window{30000};
        std::chrono::milliseconds census_lookback{30000};
        std::chrono::milliseconds poll_interval{250};
        std::size_t max_census_entries = 200;
        // While the daemon lives, one tick per ring_interval: one process-table
        // snapshot into the pre-death ring (ring_span of samples, at most max_ring_identities distinct processes held)
        // and one read of the daemon's parent pid number. At the death the ring is written (max_ring_entries lines).
        std::chrono::milliseconds ring_interval{1000};
        std::chrono::milliseconds ring_span{60000};
        std::size_t max_ring_entries = 1000;
        std::size_t max_ring_identities = 8192;
    };

    // Whether the process that holds the daemon's parent pid number now (created at
    // `holder_created`) is NOT the daemon's parent. `parent_created` is the parent's own creation time when the witness
    // could read it (a holder no younger than the daemon at the witness's start); nullopt when the number was already
    // free. A real parent was created no later than the daemon, so a younger holder is always a stranger. Pure.
    [[nodiscard]] bool parent_number_reused(
        std::uint64_t daemon_created, std::optional<std::uint64_t> parent_created, std::uint64_t holder_created);

    // `rest` = the arguments after kWitnessFlag: exactly "<pid> <creationTime>",
    // both all digits and non-zero. Sets `error` otherwise. The paths and the
    // windows are left at their defaults (empty paths).
    [[nodiscard]] std::optional<WitnessOptions> parse_witness_args(const std::vector<std::string>& rest, std::string& error);

    // The witness itself; blocks until the daemon ends and the census is
    // written (or returns at once when it cannot watch). 0 = it watched the
    // daemon end; 1 = it could not watch (open failed, creation time
    // mismatch, already watched by another witness); kExitUsage off Windows.
    [[nodiscard]] int run_witness(const WitnessOptions& options);

    // The CLI entry point (`args` = everything after kWitnessFlag): parses,
    // fills log_path / record_dir from the environment, and applies
    // KAARNE_WITNESS_CENSUS_MS.
    [[nodiscard]] int run_witness_command(const std::vector<std::string>& args);

    // <home>/daemon-witness-<daemonPid>.json
    struct WitnessRecord
    {
        std::uint32_t witness_pid = 0;
        std::uint64_t witness_start_token = 0;
        std::uint32_t daemon_pid = 0;
        std::uint64_t daemon_creation_time = 0;
        std::string started_at; // UTC
        std::string log;        // the log it appends to
    };
    [[nodiscard]] std::filesystem::path witness_record_path(const std::filesystem::path& home, std::uint32_t daemon_pid);
    [[nodiscard]] bool write_witness_record(const std::filesystem::path& path, const WitnessRecord& record);
    [[nodiscard]] std::optional<WitnessRecord> read_witness_record(const std::filesystem::path& path);
    bool remove_witness_record_if_owned(const std::filesystem::path& path, std::uint32_t witness_pid, std::uint64_t witness_start_token);

    // What `kaarne doctor` reports: the daemon <home>/daemon-process.json
    // names (live by pid + creation time), and whether a witness is alive
    // for exactly that daemon. A witness counts only when its record names
    // the same (pid, creation time) and the witness itself is alive by its
    // own (pid, start token).
    struct WitnessStatus
    {
        bool daemon_live = false;
        std::uint32_t daemon_pid = 0;
        int daemon_port = 0;
        bool daemon_detached = false;
        bool witness_alive = false;
        std::uint32_t witness_pid = 0;
        std::string witness_started_at;
        std::string witness_log;
        std::string reason; // why no witness counts, when witness_alive is false and daemon_live is true
    };
    [[nodiscard]] WitnessStatus daemon_witness_status(const std::filesystem::path& home);

    // ---------------------------------------------------------------
    // Leaving a launcher's Job Object that forbids breakaway.
    //
    // `kaarne --detach` (scripts/detach-job-harness.sh) run inside a Job with KILL_ON_JOB_CLOSE and without
    // BREAKAWAY_OK keeps the daemon in that job (CREATE_BREAKAWAY_FROM_JOB is refused, ERROR_ACCESS_DENIED), and the
    // daemon DIES when the job closes -- e.g. when the app that launched `kaarne --detach` ends its session.
    //
    // The escape (Windows only): when the breakaway is refused, --detach asks WMI (Win32_Process.Create, COM, no admin;
    // the new process is created by the WMI service, outside the launcher's job) to start
    //   kaarne.exe --detach-relay <specFile> <resultFile>
    // The relay is not in the job, so its own CreateProcessW of the daemon is an ordinary launch (same flags, same two
    // inherited handles). WMI hands the relay its service's baseline environment, not the launcher's, so the launcher
    // writes the environment the daemon must see into <specFile> first: every KAARNE_ variable and every variable
    // that decides a root (USERPROFILE, HOME, APPDATA, LOCALAPPDATA, CLAUDE_PROJECT_DIR) whose NAME is not secret-looking
    // (is_secret_env_name). The relay reads and deletes the file, applies it, launches, writes {"pid":N} (or
    // {"error":"..."}) to <resultFile> and exits. The daemon reports how it was started as /api/version job.detachMode
    // (kDetachMode*).
    //
    // ONE DATA ROOT (a relayed daemon once took the real profile for a launcher's scratch one). The
    // launcher also writes what it resolved: its data root (resolve_data_root_from_env) and home (kaarne_home_dir). The
    // relay replaces its baseline's carried variables with the launcher's, resolves both again, and on a difference
    // answers {"error"} before anything starts; the launcher then warns with both paths and starts the daemon in the job,
    // in its own environment. KAARNE_HOME is deliberately not set to the resolved home: a value naming the default home
    // changes where the logs go (LogPath.hpp). Once a relayed daemon serves, the launcher compares the data root line the
    // daemon printed, and on a difference stops that daemon and fails.
    //
    // NESTED JOBS: a breakaway leaves only the jobs that allow it and stops at the first one up the chain
    // that does not, so CreateProcessW can succeed while the child is still in a job (an app's session job around a
    // node/libuv shell's job). The breakaway child is therefore created suspended and asked IsProcessInJob first; still in
    // a job, it is ended unresumed through its creation handle and the launch goes on as if the breakaway was refused.
    // "breakaway" thus always means "outside every job".
    //
    // KAARNE_DETACH_RELAY=0|off|false switches the relay off (the daemon then stays in the job).
    // ---------------------------------------------------------------
    inline constexpr const char* kDetachRelayFlag = "--detach-relay";
    inline constexpr const char* kDetachModeEnv = "DETACH_MODE";   // brand_env name: the daemon's own record of how it started
    inline constexpr const char* kDetachRelayKnob = "DETACH_RELAY"; // brand_env name of the on/off knob
    inline constexpr const char* kDetachModeNone = "none";           // the launcher was not in a job
    inline constexpr const char* kDetachModeBreakaway = "breakaway"; // CREATE_BREAKAWAY_FROM_JOB took it out of every job
    inline constexpr const char* kDetachModeRelay = "wmi-relay";     // breakaway refused; escaped through the WMI relay
    inline constexpr const char* kDetachModeInJob = "in-job";        // breakaway refused and no escape worked: it can die with the job

    // false when KAARNE_DETACH_RELAY is 0, off, false or no.
    [[nodiscard]] bool detach_relay_enabled();

    // The environment entries the relay carries: names starting KAARNE_ (any case) and
    // USERPROFILE, HOME, APPDATA, LOCALAPPDATA and CLAUDE_PROJECT_DIR, that are not secret-looking, and not the
    // detach-mode variable itself. Order preserved.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> detach_relay_env_entries(
        const std::vector<std::pair<std::string, std::string>>& environment);

    // Of the relay's baseline names, those of the kind it carries that the launcher did not hand it: unset them, or the
    // baseline's value would decide. A secret-looking name is never in this list (the user's environment is where one
    // reaches a relayed daemon). Order preserved.
    [[nodiscard]] std::vector<std::string> detach_relay_names_to_clear(const std::vector<std::string>& baseline_names,
        const std::vector<std::pair<std::string, std::string>>& carried);

    // What the launcher hands the relay in <specFile> (JSON {"env":{..},"stdoutLog":"..","mode":"..","childArgs":[..],
    // "expectDataRoot":"..","expectHome":".."}): everything but the two paths, so the relay's own command line is two plain
    // positionals.
    struct DetachRelaySpec
    {
        std::vector<std::pair<std::string, std::string>> env; // already filtered by detach_relay_env_entries
        std::filesystem::path stdout_log;
        std::string mode;
        std::vector<std::string> child_args;
        std::string expect_data_root; // the launcher's resolve_data_root_from_env().dir
        std::string expect_home;      // the launcher's kaarne_home_dir()
    };
    [[nodiscard]] std::string detach_relay_spec_json(const DetachRelaySpec& spec);
    // Sets `error` (and returns nullopt) for non-JSON, a missing/empty stdoutLog, mode, childArgs, expectDataRoot or
    // expectHome, or a non-string entry.
    [[nodiscard]] std::optional<DetachRelaySpec> parse_detach_relay_spec(const std::string& text, std::string& error);

    // Two paths name one root: normalised, then by this OS's rule (Windows ASCII case-insensitive). Pure.
    [[nodiscard]] bool same_data_root_path(const std::string& a, const std::string& b);
    // Empty when `data_root` and `home` are what the spec expects, else a sentence naming each path that differs. Pure.
    [[nodiscard]] std::string detach_relay_root_mismatch(const DetachRelaySpec& spec, const std::string& data_root, const std::string& home);
    // The line a daemon prints at start, "<marker><dir> (source=<source>)". This build writes
    // kDataRootMarker (main.cpp), the only spelling a reader takes.
    inline constexpr std::string_view kDataRootMarker = "Kaarne data root: ";
    // The path in the last data root line of a daemon's output; nullopt without one. Pure.
    [[nodiscard]] std::optional<std::string> daemon_printed_data_root(const std::string& text);

    // ---------------------------------------------------------------
    // The next daemon start tells the
    // user, in ONE Inbox thread, that the previous daemon died without being
    // asked to. The witness's own `daemon-ended` line in daemon-control.log is
    // the only source: a line that says stopRequestSeen=no is "an unexpected
    // death", owed until a start's `daemon-death-reported` line covers it (not until a later daemon merely STARTED -- one that never
    // reported, and ended on a stop request, buried it). The latest owed death
    // is the one told; its report covers the earlier ones. A --stop / --restart
    // death says stopRequestSeen=yes and is never reported. EXACTLY ONCE: the thread id is derived from the death's own
    // identity (pid, creation time, time of death), so a second start, a crash
    // loop or two daemons racing on one database find the thread already there
    // (Storage::tell_user_once; a resolved thread still counts). No schema change.
    // Off Windows there is no witness, so there is never a line to report.
    // ---------------------------------------------------------------
    struct UnexpectedDeath
    {
        std::uint32_t pid = 0;
        std::string created;       // the dead daemon's creation time, as the witness wrote it
        std::string exit_code;     // decimal, or "unknown"
        std::string exit_code_hex; // "0x0000008F", or "unknown"
        std::string died_at;       // "2026-11-10T13:49:34.123Z" (the OS exit time; or the witness's clock)
    };

    // The death to report from daemon-control.log's text, or nullopt: no
    // `daemon-ended` line says stopRequestSeen=no (yes, or not saying no, is no
    // death); a `daemon-death-reported` line for it or for a LATER death, with
    // thread=new|existing, follows it (an earlier start posted it; a
    // thread=failed one is tried again); or the line names this very process
    // (`own_pid` with `own_created`, the witness's text for our creation time).
    // The newest death still owed is returned.
    // Lines of another shape (the -ring/-census blocks, a torn line) are skipped. Pure.
    [[nodiscard]] std::optional<UnexpectedDeath> last_unexpected_death(
        std::string_view log_text, std::uint32_t own_pid, std::string_view own_created);

    // The same, reading the last `max_bytes` of `log` (a partial first line is dropped). nullopt when unreadable.
    [[nodiscard]] std::optional<UnexpectedDeath> read_last_unexpected_death(
        const std::filesystem::path& log, std::uint32_t own_pid, std::string_view own_created, std::uintmax_t max_bytes = 4u * 1024u * 1024u);

    // Whole minutes from `iso_utc` ("YYYY-MM-DDTHH:MM:SS[.mmm]Z") to `now`; nullopt when unparseable or in the future. Pure.
    [[nodiscard]] std::optional<long long> minutes_since(std::string_view iso_utc, std::chrono::system_clock::time_point now);

    // "daemon-death|<pid>|<created>|<diedAt>": the once-key of the Inbox thread. Pure.
    [[nodiscard]] std::string unexpected_death_once_key(const UnexpectedDeath& death);

    // The thread text: previous daemon pid, exit code, time of death, minutes
    // down, this daemon's pid/port/start, and the source file. No command line. Pure.
    [[nodiscard]] std::string unexpected_death_notice(const UnexpectedDeath& death, std::chrono::system_clock::time_point now,
        std::uint32_t own_pid, int own_port, const std::string& log_path);

    // The witness's text for a creation time (the `created=` field), e.g. for own_created above.
    [[nodiscard]] std::string start_token_text(std::uint64_t token);

    // daemon-control.log of this process's KAARNE_HOME (KAARNE_DAEMON_CONTROL_LOG overrides).
    [[nodiscard]] std::filesystem::path control_log_path();

    // Posts the thread through Storage::tell_user_once into the default
    // workspace (KAARNE_DEFAULT_WORKSPACE, else the first). true = created now,
    // false = it already existed; an error string when there is no workspace or
    // the write failed. Runs on the caller's connection (the daemon: its
    // WriteQueue's writer thread); touches only message_thread, mailbox and
    // thread_participant.
    [[nodiscard]] std::expected<bool, std::string> tell_owner_of_unexpected_death(
        Storage::Database& db, const UnexpectedDeath& death, const std::string& text);

    // The one line daemon-control.log gets about it:
    // "daemon-death-reported pid=<dead> diedAt=<utc> thread=<new|existing|failed> by=<own pid> [error=...]".
    [[nodiscard]] std::string unexpected_death_reported_line(
        const UnexpectedDeath& death, const std::expected<bool, std::string>& told, std::uint32_t own_pid);
    // Appends `line` to `log` with the usual "<utc ms> " prefix, atomically. False on failure.
    bool append_control_log_line(const std::filesystem::path& log, const std::string& line);

    // The startup's two halves. First (the daemon's main thread, once bound;
    // file I/O only): what to report, or nullopt. Then (the WriteQueue's
    // writer thread): the thread and the daemon-death-reported line.
    struct DeathNotice
    {
        UnexpectedDeath death;
        std::string text;
    };
    [[nodiscard]] std::optional<DeathNotice> unexpected_death_notice_at_startup(const std::filesystem::path& log, std::uint32_t own_pid,
        std::uint64_t own_creation_time, int own_port, std::chrono::system_clock::time_point now);
    std::expected<bool, std::string> post_unexpected_death_notice(
        Storage::Database& db, const DeathNotice& notice, const std::filesystem::path& log, std::uint32_t own_pid);

    // {kDetachRelayFlag, specFile, resultFile}. Pure.
    [[nodiscard]] std::vector<std::string> detach_relay_command_args(
        const std::filesystem::path& spec_file, const std::filesystem::path& result_file);
    // `rest` = the arguments after kDetachRelayFlag: exactly <specFile> <resultFile>, both non-empty. {spec, result}.
    [[nodiscard]] std::optional<std::pair<std::filesystem::path, std::filesystem::path>> parse_detach_relay_args(
        const std::vector<std::string>& rest, std::string& error);
    // The CLI entry point (`args` = everything after kDetachRelayFlag). 0 = the child was launched and its pid is in
    // the result file; 1 = it was not (the result file says why); kExitUsage on a malformed command line or off Windows.
    [[nodiscard]] int run_detach_relay_command(const std::vector<std::string>& args);
} // namespace kaarne::DaemonControl
