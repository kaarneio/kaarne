// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// `kaarne desktop [--port N] [--stop|--status] [--json]` -- one word that starts (or stops) the daemon, the model
// host and the desktop shell together on loopback.
//
//   start   daemon -> model host -> shell. Every step is idempotent ("already running" counts as up). The daemon is
//           confirmed by /api/version (20 s), the model host by its status file saying `running` (10 s); the shell
//           is spawned only when kaarne-desktop(.exe) is a sibling of this exe,
//           with KAARNE_URL=http://127.0.0.1:N.
//   stop    model host -> daemon. The shell is NEVER closed (a window the user owns), and nothing is ever killed:
//           a daemon that will not stop is named, with `kaarne --restart --force-after S` as the way out.
//   status  the same table, read-only.
//
// Exit codes: 0 every requested piece is up / stopped, 1 a piece failed (the table names it), 2 usage.
//
// Layout: parse_args and plan_steps are PURE; execute() drives the plan through `Seams` (every process, probe,
// file and clock access is a std::function), and make_real_seams() is the one place that binds the seams to
// DaemonControl, ModelHost, Platform::DetachedChild and the real clock. Tests run execute() on fakes only.

#include "kaarne/DaemonControl.hpp"

#include <chrono>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Desktop
{
    inline constexpr int kDefaultPort = 8779; // the desktop shell's own default server port
    inline constexpr std::chrono::milliseconds kDaemonConfirmBudget{20000};
    inline constexpr std::chrono::milliseconds kHostConfirmBudget{10000};
    inline constexpr std::chrono::milliseconds kPollInterval{500};

    inline constexpr std::string_view kDetachUnavailable = "detach unavailable on this platform";

    enum class Action
    {
        start,
        stop,
        status,
    };

    struct Options
    {
        Action action = Action::start;
        int port = kDefaultPort;
        bool json = false;
    };

    // `args` = everything after the word `desktop`. `default_port` applies when --port is absent. Error text
    // names the offending token (the handler prints it with the usage line and exits 2).
    [[nodiscard]] std::expected<Options, std::string> parse_args(const std::vector<std::string>& args, int default_port = kDefaultPort);
    [[nodiscard]] std::string_view usage_line();

    enum class Piece
    {
        daemon,
        model_host,
        shell,
    };
    [[nodiscard]] std::string_view piece_name(Piece piece); // "daemon", "model host", "shell"

    enum class PieceState
    {
        up,          // running (start / status)
        stopped,     // was running, stopped now (stop)
        down,        // not running (status; stop of a piece that was not running)
        skipped,     // not part of this run (reason in the detail)
        failed,      // a step failed (the detail names it)
        unconfirmed, // started, but not seen answering within its budget: "starting (not confirmed)"
        unavailable, // this platform cannot do it yet (POSIX detach/stop)
        not_tracked, // the shell on stop / status: it is a window the user owns
    };
    [[nodiscard]] std::string_view state_name(PieceState state);
    // failed / unconfirmed / unavailable: the exit code is 1 when any piece is one of these.
    [[nodiscard]] bool is_problem(PieceState state);

    // What the plan needs to know about the machine -- three booleans, so the plan itself stays pure.
    struct PlanFacts
    {
        bool model_host_config_present = false; // <KAARNE_HOME>/model-host.json exists
        bool shell_present = false;             // kaarne-desktop(.exe) beside this exe (the new name only)
        bool detach_supported = true;           // DaemonControl detach/stop work here (Windows today)
    };

    enum class Verb
    {
        start,
        stop,
        report,
    };

    struct Step
    {
        Piece piece = Piece::daemon;
        Verb verb = Verb::report;
        bool run = false;                   // false: not executed, `state` + `reason` are the answer
        PieceState state = PieceState::skipped; // the state a non-run step reports
        std::string reason;
    };

    // The ordered steps for `action`: start = daemon, model host, shell; stop = model host, daemon, shell (never
    // closed); status = all three, read-only.
    [[nodiscard]] std::vector<Step> plan_steps(Action action, const PlanFacts& facts);

    struct PieceReport
    {
        Piece piece = Piece::daemon;
        PieceState state = PieceState::skipped;
        std::string detail;
        std::optional<long long> pid;
        std::string log; // path of the piece's stdout log, "" = none
    };

    struct Outcome
    {
        int exit_code = 0;
        std::vector<PieceReport> pieces;
    };

    // One read of <KAARNE_HOME>/model-host-status.json joined with the host's process record.
    struct HostSnapshot
    {
        bool present = false;      // a status file exists and parsed
        std::string state;         // "running" | "stopping" | "stopped"
        std::optional<long long> pid;
        bool process_live = false; // the pid in the file is a live process of that start token
        std::optional<std::string> config_error;
        std::vector<std::pair<std::string, std::string>> servers; // name -> state
    };

    struct Seams
    {
        // facts
        std::function<bool()> detach_supported;
        std::function<bool()> model_host_config_present;
        std::function<std::optional<std::filesystem::path>()> shell_path;
        std::function<std::string(Piece)> log_path;
        // the daemon (DaemonControl::run_detach / run_stop with the full argument vector, flag first)
        std::function<int(const std::vector<std::string>&)> daemon_detach;
        std::function<int(const std::vector<std::string>&)> daemon_stop;
        std::function<DaemonControl::VersionProbe(int port, int timeout_seconds)> probe_version;
        // A message when something that is NOT a Kaarne daemon holds `port` (listening, no /api/version answer, no
        // singleton), nullopt when the port is free or a Kaarne daemon's.
        std::function<std::optional<std::string>(int port)> foreign_port_holder;
        std::function<std::vector<std::uint32_t>(int port)> port_listeners;
        std::function<std::optional<long long>(int port)> daemon_record_pid;
        // the model host (ModelHost::run_host / run_stop; `run_host` args exclude the word "run")
        std::function<int(const std::vector<std::string>&, std::ostream&, std::ostream&)> host_run;
        std::function<int(std::ostream&, std::ostream&)> host_stop;
        std::function<HostSnapshot()> host_snapshot;
        // the shell: start the desktop binary with KAARNE_URL=http://127.0.0.1:<port> and let go; the pid or the error
        std::function<std::expected<long long, std::string>(const std::filesystem::path& exe, int port)> spawn_shell;
        // time
        std::function<std::chrono::milliseconds()> now;
        std::function<void(std::chrono::milliseconds)> sleep;
    };

    // The seams bound to the real world (DaemonControl, ModelHost, Platform, steady_clock).
    [[nodiscard]] Seams make_real_seams();

    // Runs `options` through `seams`. Prose from the pieces' own entry points goes to out/err as they run; the
    // returned Outcome is what format_table / format_json print.
    [[nodiscard]] Outcome execute(const Options& options, const Seams& seams, std::ostream& out, std::ostream& err);

    [[nodiscard]] std::string format_table(const Options& options, const Outcome& outcome);
    [[nodiscard]] std::string format_json(const Options& options, const Outcome& outcome);

    // The whole word: parse, execute with the real seams, print. `args` = everything after `desktop`.
    [[nodiscard]] int run_desktop(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
} // namespace kaarne::Desktop
