// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The generic dispatcher main.cpp hands a non-empty
// argv to (an empty argv is the daemon start, which main.cpp keeps).
//
// 1. PARTITION the whole command line before anything runs. A dash command
//    token (CommandTable.hpp) starts a new segment anywhere, unless it is the
//    value of the current command's value option. A bare command word starts
//    a new segment only once the current command's positional budget is
//    spent (`setup --role model-host`, `--add-workspace gate` keep their
//    argument). A command whose row sets owns_rest_of_line (model-host)
//    keeps every later token, dash commands included. Every
//    other token belongs to the current command and is
//    validated by that command's own run_* exactly as before. A token before
//    the first command -- an unknown flag, an unknown bare word, "" -- is
//    refused: usage on stderr, exit 2, nothing runs. `--help`/`-h`/`help`
//    as the FIRST argument prints usage on stdout and exits 0, nothing runs.
// 2. SORT the segments by table priority (stable: the same command given
//    twice runs in the order given).
// 3. RUN them one by one. Before each, the admin-principal precondition
//    (AdminGate) is evaluated -- at that command's turn, so an admin created
//    earlier in the same line counts. A refusal exits kExitAdminRequired
//    (77); a store that cannot be checked fails closed with exit 1. The
//    first non-zero exit stops the sequence; with two or more commands a
//    line on stderr names what completed and what did not run. A single
//    command's own output is unchanged (no extra line).

#include "kaarne/Cli/CLIHandler.hpp"
#include "kaarne/Cli/CommandTable.hpp"

#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace kaarne::Cli
{
    inline constexpr int kExitUsage = 2;
    // sysexits.h EX_NOPERM: distinct from 1 (error), 2 (usage) and
    // DaemonControl's 3/4/5.
    inline constexpr int kExitAdminRequired = 77;

    struct AdminPrincipalStatus
    {
        enum class State
        {
            present,
            absent,
            unknown, // the store could not be checked -- fail closed
        };
        State state = State::unknown;
        std::string detail; // absent: the database path; unknown: the error
    };
    using AdminPrincipalProbe = std::function<AdminPrincipalStatus()>;

    // The production probe: the database path every offline admin command
    // opens (resolve_database_path over KAARNE_REPO_ROOT, KAARNE_PROJECT_ROOT,
    // CLAUDE_PROJECT_DIR, ./.kaarne/kaarne.db). A missing file is `absent` and
    // is never created; otherwise Database::open_read_only +
    // Storage::count_active_admins -- no migration, no write.
    [[nodiscard]] AdminPrincipalStatus probe_admin_principal();

    struct Segment
    {
        const CommandSpec* spec = nullptr;
        std::string token;             // as typed (name or alias)
        std::vector<std::string> args; // the rest of this command's segment
    };

    struct Partition
    {
        bool help = false;          // first argument was --help/-h/help
        std::string error;          // non-empty: refused (exit 2), names the token
        std::vector<Segment> segments; // in the order given
    };

    [[nodiscard]] Partition partition_command_line(const std::vector<std::string>& args);

    // The top-level usage text, generated from kCommandTable.
    [[nodiscard]] std::string usage_text();

    // What a daemon-start handler needs from main.cpp, which owns the http
    // daemon's lifecycle (console-ctrl/teardown wiring).
    struct DaemonHooks
    {
        std::function<int(int port)> run_detached_http_daemon;
        std::function<void(const std::string& line)> write_server_log_line;
    };

    // One handler per kCommandTable row (the production set).
    [[nodiscard]] std::vector<std::unique_ptr<CLIHandler>> make_default_handlers(const DaemonHooks& hooks);

    // The generic dispatcher (args non-empty). `handlers` must hold one
    // handler per row it may be asked to run; a missing one is an internal
    // error (exit 1).
    [[nodiscard]] int dispatch(const std::vector<std::string>& args, std::span<CLIHandler* const> handlers,
        const AdminPrincipalProbe& probe, std::ostream& out, std::ostream& err);

    // main.cpp's one call: the default handlers + the production probe on
    // std::cout/std::cerr.
    [[nodiscard]] int run_command_line(const std::vector<std::string>& args, const DaemonHooks& hooks);
} // namespace kaarne::Cli
