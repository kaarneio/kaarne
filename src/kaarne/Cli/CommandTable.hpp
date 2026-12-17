// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// THE COMMAND TABLE:
// every command and admin flag of the top-level `kaarne` command
// line, its internal priority, whether it needs an admin principal, and the
// small amount of argument shape the dispatcher needs to split one command
// line into per-command segments. Usage text is generated from it
// (Dispatcher.hpp usage_text()).
//
// Commands are found anywhere in the command
// line, order given does not matter; this table assigns each an internal
// priority; the matched commands run one by one in that order inside one
// invocation (lower priority value first); every command refuses its work
// unless an admin principal already exists -- the bootstrap that creates the
// first admin, and `setup`, are the exception.
//
// EXEMPTIONS (AdminGate::exempt; each row carries its own `exempt_reason`,
// checked non-empty by tests/cli_handler_test.cpp):
//   --add-principal  bootstrap: exempt only when its own arguments carry
//                    --admin (it creates an admin); without --admin it needs
//                    one like every other command (AdminGate::bootstrap).
//   setup            the install wizard runs before anything exists.
//   --version        prints the version; reads nothing.
//   storage, doctor, claudemd
//                    read-only reports / text, no database write; doctor in particular
//                    has to work on a broken or empty install.
//   desktop          starts/stops the daemon, model host and shell; no database of
//                    its own.
//   gate, model-host no database at all; they keep their verbs and behaviour.
//   --stop, --restart, --detach, --detached-child, --witness-daemon, --detach-relay
//                    daemon control: server start/stop paths, not data
//                    commands; the daemon itself needs no
//                    principal on loopback.
// `--help`/`-h`/`help` is not a row: it is only recognised as the FIRST
// argument and short-circuits (usage on stdout, exit 0, nothing runs).

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace kaarne::Cli
{
    enum class AdminGate
    {
        required,  // refused (exit kExitAdminRequired) unless an admin principal exists
        exempt,    // never checked
        bootstrap, // exempt when its own arguments carry --admin, else required
    };

    enum class UsageGroup
    {
        general,        // --version
        command,        // bare words: setup, claudemd, gate, storage, doctor, model-host, desktop
        daemon_control, // --detach, --stop, --restart, --detached-child, --witness-daemon, --detach-relay
        admin_flag,     // the offline admin flags
    };

    // Positional budget meaning "every bare word after the command is its
    // own" (model-host's `[<args>...]`).
    inline constexpr int kUnboundedPositionals = -1;

    struct CommandSpec
    {
        std::string_view name;
        std::span<const std::string_view> aliases;
        int priority = 0;
        AdminGate gate = AdminGate::required;
        std::string_view exempt_reason; // non-empty exactly when gate != required
        // How many bare words this command takes as its own arguments. Only
        // used to decide whether a bare word that is ALSO a command name
        // (`setup`, `gate`, ...) is this command's argument or the start of
        // the next command; the handler still validates its own arguments.
        int max_positionals = 0;
        // Options whose NEXT token is a value (never a command), e.g.
        // `setup --role model-host`.
        std::span<const std::string_view> value_options;
        UsageGroup group = UsageGroup::admin_flag;
        // Every token after this command is its
        // own, dash command tokens included -- a verb namespace whose verbs
        // take flags that are also top-level commands (`model-host run
        // --detach` must reach the model host, not start the http daemon's
        // --detach after it).
        bool owns_rest_of_line = false;
        std::string_view synopsis; // the usage line's left column
        std::string_view summary;  // the usage line's right column ("" = none); '\n' continues
    };

    namespace detail
    {
        inline constexpr std::array<std::string_view, 1> kVersionAliases{"-V"};

        inline constexpr std::array<std::string_view, 3> kAddPrincipalValues{"--label", "--workspace", "--role"};
        inline constexpr std::array<std::string_view, 1> kLabelValue{"--label"};
        inline constexpr std::array<std::string_view, 1> kRoleValue{"--role"};
        inline constexpr std::array<std::string_view, 14> kAgentProfileValues{"--role", "--allowed-tools", "--endpoint", "--model",
            "--effort", "--permission-mode", "--system-prompt", "--can-delegate", "--can-notify-users", "--can-build-primary-checkout",
            "--can-read-all-transcripts", "--can-view-processes", "--can-launch-metered", "--default-brief-ref"};
        inline constexpr std::array<std::string_view, 4> kSetStorageValues{"--dsn", "--schema", "--password-env", "--pool-readers"};
        inline constexpr std::array<std::string_view, 5> kCacheBackendValues{"--endpoint", "--bucket", "--region", "--prefix", "--use-ssl"};
        inline constexpr std::array<std::string_view, 5> kReapWorktreesValues{"--older-than", "--repo", "--unowned-older-than-days",
            "--delete-listed-branches", "--merged-into"};
        inline constexpr std::array<std::string_view, 1> kReapQuickChatValues{"--older-than-days"};
        inline constexpr std::array<std::string_view, 1> kMemoryValues{"--retention-days"};
        inline constexpr std::array<std::string_view, 2> kMoveRootValues{"--expected-count", "--job"};
        inline constexpr std::array<std::string_view, 4> kRenameSymbolsValues{"--expected-count", "--job", "--name-map", "--name-map-file"};
        inline constexpr std::array<std::string_view, 4> kAssignRepoValues{"--expected-count", "--job", "--key", "--take"};
        inline constexpr std::array<std::string_view, 4> kRenameWorkspaceValues{"--expected-count", "--job", "--label", "--folder"};
        inline constexpr std::array<std::string_view, 17> kSetupValues{"--role", "--project-root", "--command", "--port", "--unit-path",
            "--unit-template", "--desktop-dir", "--url", "--token", "--token-env", "--workspace", "--repo", "--mcp-json", "--claude-md",
            "--claude-settings", "--profiles-dir", "--briefs-dir"};
        inline constexpr std::array<std::string_view, 2> kDoctorValues{"--port", "--project-root"};
        inline constexpr std::array<std::string_view, 2> kLintMacrosValues{"--scope", "--channel"};
        inline constexpr std::array<std::string_view, 4> kGateValues{"--owner", "--winpid", "--dir", "--timeout-sec"};
        inline constexpr std::array<std::string_view, 1> kPortValue{"--port"};
        inline constexpr std::array<std::string_view, 2> kRestartValues{"--port", "--force-after"};

        // Shared exemption reasons.
        inline constexpr std::string_view kDaemonControlReason =
            "daemon control: a server start/stop path, not a data command (Chief default); daemon and CI tests run it in scratch homes";
    } // namespace detail

    // Ordered by priority. Unique names, aliases and priorities are checked
    // below at compile time.
    inline constexpr std::array kCommandTable{
        // --- 0: general ---
        CommandSpec{.name = "--version", .aliases = detail::kVersionAliases, .priority = 0, .gate = AdminGate::exempt,
            .exempt_reason = "prints the build's version line; reads nothing (Chief default)", .group = UsageGroup::general,
            .synopsis = "--version, -V", .summary = "print the version (git sha, build time)"},

        // --- 10-12: bootstrap, install, principals ---
        CommandSpec{.name = "--add-principal", .priority = 10, .gate = AdminGate::bootstrap,
            .exempt_reason = "bootstrap: creating an admin principal (--admin) is how the first one comes to exist",
            .max_positionals = 1, .value_options = detail::kAddPrincipalValues,
            .synopsis = "--add-principal <slug> [--admin] [--label T] [--workspace W --role R]",
            .summary = "mint a principal and print its token once"},
        CommandSpec{.name = "setup", .priority = 11, .gate = AdminGate::exempt,
            .exempt_reason = "the install wizard runs before anything exists", .value_options = detail::kSetupValues,
            .group = UsageGroup::command, .synopsis = "setup", .summary = "run the interactive install wizard"},
        CommandSpec{.name = "--remove-principal", .priority = 12, .max_positionals = 1, .synopsis = "--remove-principal <slug>",
            .summary = "delete a principal row"},

        // --- 20-25: workspaces and repos ---
        CommandSpec{.name = "--add-workspace", .priority = 20, .max_positionals = 1, .value_options = detail::kLabelValue,
            .synopsis = "--add-workspace <slug> [--label T]"},
        CommandSpec{.name = "--set-member", .priority = 21, .max_positionals = 2, .value_options = detail::kRoleValue,
            .synopsis = "--set-member <workspace> <principal> --role R"},
        CommandSpec{.name = "--add-repo", .priority = 22, .max_positionals = 2, .synopsis = "--add-repo <workspace> <key>"},
        // A repo in another workspace goes through the move_repo job (dry run first).
        CommandSpec{.name = "--assign-repo", .priority = 23, .max_positionals = 2, .value_options = detail::kAssignRepoValues,
            .synopsis = "--assign-repo <workspace> <repo> [--key K] [--take ID]... [--apply --expected-count N]"},
        CommandSpec{.name = "--rebind-repo-root", .priority = 24, .max_positionals = 2,
            .synopsis = "--rebind-repo-root <root_path> <new_local_root>"},
        CommandSpec{.name = "--set-auto-repair", .priority = 25, .max_positionals = 2, .synopsis = "--set-auto-repair <workspace/repo> on|off"},
        // A dry run unless --apply; the job itself is Storage/MoveRoot.hpp.
        CommandSpec{.name = "move-root", .priority = 26, .max_positionals = 2, .value_options = detail::kMoveRootValues,
            .group = UsageGroup::command,
            .synopsis = "move-root <old folder> <new folder> [--apply --expected-count N] [--json]\nmove-root --job <id> --expected-count N|--resume",
            .summary = "a folder moved: rename Kaarne's own folders,\nre-root every repo, fix the stored paths (dry run first)"},
        // A dry run unless --prepare; the job itself is Storage/RenamePath.hpp.
        CommandSpec{.name = "rename-path", .priority = 27, .max_positionals = 3, .value_options = detail::kMoveRootValues,
            .group = UsageGroup::command,
            .synopsis = "rename-path <workspace/repo> <old prefix> <new prefix> [--prepare --expected-count N] [--json]\nrename-path --job <id> --resume",
            .summary = "a folder was renamed inside a repo: keep its\nfile ids and history under the new path (dry run first)"},
        // A dry run unless --apply; the job itself is Storage/NameOps.hpp.
        CommandSpec{.name = "rename-workspace", .priority = 28, .max_positionals = 2, .value_options = detail::kRenameWorkspaceValues,
            .group = UsageGroup::command,
            .synopsis = "rename-workspace <old slug> <new slug> [--label T] [--folder FROM=TO]... [--apply --expected-count N]\n"
                        "rename-workspace --job <id> --expected-count N|--resume",
            .summary = "rename a workspace in place: the old slug and\nrepo names keep resolving, moved rows are marked (dry run first)"},
        // A dry run unless --apply; the job itself is Storage/MergeWorkspace.hpp.
        CommandSpec{.name = "merge-workspace", .priority = 29, .max_positionals = 2, .value_options = detail::kMoveRootValues,
            .group = UsageGroup::command,
            .synopsis = "merge-workspace <from slug> <into slug> [--apply --expected-count N]\n"
                        "merge-workspace --job <id> --expected-count N|--resume",
            .summary = "merge one workspace into another (NOT reversible):\ncollisions are kept both, renamed -from-<slug> (dry run first)"},

        // --- 30-34: agent profiles ---
        CommandSpec{.name = "--add-agent-profile", .priority = 30, .max_positionals = 2, .value_options = detail::kAgentProfileValues,
            .synopsis = "--add-agent-profile <workspace> <name> --role C [...]"},
        CommandSpec{.name = "--edit-agent-profile", .priority = 31, .max_positionals = 2, .value_options = detail::kAgentProfileValues,
            .synopsis = "--edit-agent-profile <workspace> <name> [...]"},
        CommandSpec{.name = "--import-profiles", .priority = 32, .max_positionals = 2,
            .synopsis = "--import-profiles <workspace> <dir> [--skip-existing|--overwrite] [--dry-run]"},
        CommandSpec{.name = "--export-profiles", .priority = 33, .max_positionals = 2, .synopsis = "--export-profiles <workspace> <dir>"},
        CommandSpec{.name = "--check-profile-parity", .priority = 34, .max_positionals = 3,
            .synopsis = "--check-profile-parity <workspace> <name A> <name B>"},
        CommandSpec{.name = "--import-briefs", .priority = 35, .max_positionals = 2, .synopsis = "--import-briefs <workspace> <dir>"},
        // The namespace of files that do not move changed; one job over many repos.
        CommandSpec{.name = "rename-symbols", .priority = 36, .max_positionals = kUnboundedPositionals, .value_options = detail::kRenameSymbolsValues,
            .group = UsageGroup::command,
            .synopsis = "rename-symbols <workspace/repo>... --name-map Old=New|--name-map-file F [--measure|--prepare --expected-count N]\n"
                        "rename-symbols --job <id> --resume",
            .summary = "a namespace changed in files that stay put: keep\nthe symbol ids' links and history (dry run first)"},

        // --- 40-57: configuration (config.json) and build launchers ---
        CommandSpec{.name = "--set-root", .priority = 40, .max_positionals = 2, .synopsis = "--set-root build|cache|worktrees <path>"},
        CommandSpec{.name = "--set-storage", .priority = 41, .max_positionals = 1, .value_options = detail::kSetStorageValues,
            .synopsis = "--set-storage sqlite|postgres [--dsn D] [--schema S]\n[--password-env NAME] [--pool-readers N]"},
        CommandSpec{.name = "--set-cache-backend", .priority = 42, .max_positionals = 1, .value_options = detail::kCacheBackendValues,
            .synopsis = "--set-cache-backend local|s3 [--endpoint U] [--bucket B]\n[--region R] [--prefix P] [--use-ssl true|false]"},
        CommandSpec{.name = "--set-build-budget", .priority = 43, .max_positionals = 1, .synopsis = "--set-build-budget <bytes|NG>"},
        CommandSpec{.name = "--set-build-reap", .priority = 44, .max_positionals = 1, .synopsis = "--set-build-reap auto|manual"},
        CommandSpec{.name = "--set-build-reap-hours", .priority = 45, .max_positionals = 1, .synopsis = "--set-build-reap-hours <hours>"},
        CommandSpec{.name = "--set-max-worktrees", .priority = 46, .max_positionals = 1, .synopsis = "--set-max-worktrees <n>"},
        CommandSpec{.name = "--set-census-interval", .priority = 47, .max_positionals = 1, .synopsis = "--set-census-interval <seconds>"},
        CommandSpec{.name = "--set-session-reap", .priority = 48, .max_positionals = 1, .synopsis = "--set-session-reap on|off"},
        CommandSpec{.name = "--set-session-reap-hours", .priority = 49, .max_positionals = 1, .synopsis = "--set-session-reap-hours <hours>"},
        CommandSpec{.name = "--set-reap-interval", .priority = 50, .max_positionals = 1, .synopsis = "--set-reap-interval <hours>"},
        CommandSpec{.name = "--set-index-max-depth", .priority = 51, .max_positionals = 1, .synopsis = "--set-index-max-depth <N>"},
        CommandSpec{.name = "--set-index-walk-budget", .priority = 52, .max_positionals = 1, .synopsis = "--set-index-walk-budget <N>"},
        CommandSpec{.name = "--set-test-concurrency", .priority = 53, .max_positionals = 1, .synopsis = "--set-test-concurrency <n>"},
        CommandSpec{.name = "--set-build-concurrency", .priority = 54, .max_positionals = 1, .synopsis = "--set-build-concurrency <n>"},
        CommandSpec{.name = "--write-build-presets", .priority = 56, .max_positionals = 1,
            .synopsis = "--write-build-presets [--allow-worktree] [<repo-root>]"},
        CommandSpec{.name = "--write-build-launchers", .priority = 57, .max_positionals = 1,
            .synopsis = "--write-build-launchers [--check] <worktree>"},

        // --- 60: stop before maintenance (`--stop --reset-code-index --confirm --detach`) ---
        CommandSpec{.name = "--stop", .priority = 60, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .value_options = detail::kPortValue, .group = UsageGroup::daemon_control, .synopsis = "--stop [--port N] [--force]",
            .summary = "stop that daemon cleanly and wait for it"},

        // --- 61-64: maintenance ---
        CommandSpec{.name = "--backup", .priority = 61, .max_positionals = 1, .synopsis = "--backup <dir>"},
        CommandSpec{.name = "--reset-code-index", .priority = 62, .synopsis = "--reset-code-index --confirm"},
        CommandSpec{.name = "--reap-worktrees", .priority = 63, .value_options = detail::kReapWorktreesValues,
            .synopsis = "--reap-worktrees [--dry-run] [--older-than H] [--include-dirty] [--include-unowned [--unowned-older-than-days N]] [--list-branches] [--repo R] | --reap-worktrees --delete-listed-branches <file> --repo R [--merged-into REF] [--dry-run]"},
        CommandSpec{.name = "--reap-quick-chat", .priority = 64, .value_options = detail::kReapQuickChatValues,
            .synopsis = "--reap-quick-chat --dry-run|--confirm-delete [--older-than-days N]"},
        // The manually run form of the
        // hourly superseded-memory retention sweep (Storage/MemoryRetention.hpp).
        CommandSpec{.name = "memory", .priority = 65, .max_positionals = 1, .value_options = detail::kMemoryValues,
            .group = UsageGroup::command, .synopsis = "memory prune --dry-run|--confirm-delete [--retention-days N]",
            .summary = "list (or purge) superseded memories past\nmemory.superseded_retention_days"},
        // A dry run unless --confirm; the rules are Orchestrator/AdoptBacklog.hpp.
        CommandSpec{.name = "--adopt-build-folders", .priority = 66, .synopsis = "--adopt-build-folders [--dry-run|--confirm]"},

        // --- 70-73: reports (after every write above) ---
        CommandSpec{.name = "--list-principals", .priority = 70, .synopsis = "--list-principals"},
        CommandSpec{.name = "--show-roots", .priority = 71, .synopsis = "--show-roots"},
        CommandSpec{.name = "--list-build-candidates", .priority = 72, .synopsis = "--list-build-candidates"},
        CommandSpec{.name = "--tool-call-stats", .priority = 73, .synopsis = "--tool-call-stats"},

        // --- 74-78: read-only reports and the DB-free verbs ---
        // `storage export|import` extend this row (one entry point). Still exempt: an
        // export is a read; an import's target is EMPTY by default (no admin principal can exist there yet --
        // the gate would refuse every first import) and --replace is the user's explicit, offline act.
        CommandSpec{.name = "storage", .priority = 74, .gate = AdminGate::exempt,
            .exempt_reason = "check/export read the configured storage; import writes only an empty target "
                             "unless --replace, and an empty target has no admin principal to check",
            .max_positionals = 2, .group = UsageGroup::command,
            .synopsis = "storage check [--json]\nstorage export <dir|file.jsonl> [--json]\nstorage import <dir|file.jsonl> [--replace] [--json]",
            .summary = "report the configured storage backend (read-only);\ncopy every table out to JSON lines, or into an\nempty database (backend-neutral)"},
        CommandSpec{.name = "doctor", .priority = 75, .gate = AdminGate::exempt,
            .exempt_reason = "read-only install check; has to work on a broken or empty install",
            .value_options = detail::kDoctorValues, .group = UsageGroup::command, .synopsis = "doctor [--json] [--port N]",
            .summary = "check this install end to end (read-only)"},
        CommandSpec{.name = "claudemd", .priority = 76, .gate = AdminGate::exempt,
            .exempt_reason = "prints the CLAUDE.md section; touches no database", .group = UsageGroup::command,
            .synopsis = "claudemd", .summary = "print the CLAUDE.md dogfooding section"},
        CommandSpec{.name = "gate", .priority = 77, .gate = AdminGate::exempt,
            .exempt_reason = "machine-wide gate ticket queue: no database, used by manual runners in scratch homes (Chief: keeps its verbs and behaviour)",
            .max_positionals = 1, .value_options = detail::kGateValues, .group = UsageGroup::command,
            .synopsis = "gate take|queue|release", .summary = "machine-wide gate ticket queue (manual runners)"},
        CommandSpec{.name = "model-host", .priority = 78, .gate = AdminGate::exempt,
            .exempt_reason = "the model host role: no database (keeps its verbs and behaviour)",
            .max_positionals = kUnboundedPositionals, .group = UsageGroup::command, .owns_rest_of_line = true,
            .synopsis = "model-host detect|run|status|stop",
            .summary = "the model host role: find, run and keep up a\nlocal model server"},

        // --- 79: the DB-free macro lint ---
        CommandSpec{.name = "--lint-macros", .priority = 79, .gate = AdminGate::exempt,
            .exempt_reason = "offline text lint: reads files only, no database; `doctor` and CI run it on an empty install",
            .max_positionals = 1, .value_options = detail::kLintMacrosValues,
            .synopsis = "--lint-macros <file|dir> [--scope install|spawn]", .summary = "check prompt macros in briefs, role text\nand templates (offline)"},
        CommandSpec{.name = "remote-access", .priority = 80, .gate = AdminGate::exempt,
            .exempt_reason = "read-only WireGuard detection: no database, runs only `wg --version`, never elevates",
            .max_positionals = kUnboundedPositionals, .group = UsageGroup::command, .owns_rest_of_line = true,
            .synopsis = "remote-access detect [--json]",
            .summary = "is WireGuard installed and the Kaarne\ntunnel up (read-only)"},

        // --- 81: the desktop word (the design says 78 "beside model-host", taken; 80 went to remote-access on main) ---
        // `kaarne desktop [--stop|--status] [--port N] [--json]` starts or stops the daemon, the model host and the shell
        // together. It owns the rest of the line: `--stop` there is ITS flag, not the http daemon's.
        CommandSpec{.name = "desktop", .priority = 81, .gate = AdminGate::exempt,
            .exempt_reason = "starts/stops the local daemon, model host and shell; no database of its own",
            .value_options = detail::kPortValue, .group = UsageGroup::command, .owns_rest_of_line = true,
            .synopsis = "desktop [--stop|--status] [--port N] [--json]",
            .summary = "start (or stop) the daemon, the model host\nand the desktop shell together on loopback"},

        // --- 90-93: daemon start, always last ---
        CommandSpec{.name = "--restart", .priority = 90, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .value_options = detail::kRestartValues, .group = UsageGroup::daemon_control,
            .synopsis = "--restart [--port N] [--force-after S] [--json]",
            .summary = "stop it (kill it only if it is stuck), then\nstart it again the way it was launched"},
        CommandSpec{.name = "--detach", .priority = 91, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .value_options = detail::kPortValue, .group = UsageGroup::daemon_control, .synopsis = "--detach [--port N]",
            .summary = "start the daemon with no window, detached\nfrom this console; output goes to\n<KAARNE_HOME>/daemon-stdout.log"},
        CommandSpec{.name = "--detached-child", .priority = 92, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .value_options = detail::kPortValue, .group = UsageGroup::daemon_control, .synopsis = "--detached-child [--port N]",
            .summary = "internal: the daemon process --detach starts"},
        // Started by --detach beside the daemon (not under it); waits on the daemon
        // (pid + creation time) and appends how it ended, plus a process census, to daemon-control.log.
        CommandSpec{.name = "--witness-daemon", .priority = 93, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .max_positionals = 2, .group = UsageGroup::daemon_control, .synopsis = "--witness-daemon <pid> <creationTime>",
            .summary = "internal: the death witness --detach starts;\nlogs how the daemon ended to daemon-control.log"},
        // Started through WMI by --detach when the launcher's job forbids breakaway.
        CommandSpec{.name = "--detach-relay", .priority = 94, .gate = AdminGate::exempt, .exempt_reason = detail::kDaemonControlReason,
            .max_positionals = 2, .group = UsageGroup::daemon_control, .synopsis = "--detach-relay <specFile> <resultFile>",
            .summary = "internal: the relay --detach starts through WMI\nto leave a job object that forbids breakaway"},
    };

    namespace detail
    {
        [[nodiscard]] consteval bool table_is_consistent()
        {
            for (std::size_t i = 0; i < kCommandTable.size(); ++i)
            {
                const auto& row = kCommandTable[i];
                if (row.name.empty() || row.synopsis.empty())
                {
                    return false;
                }
                // Exempt/bootstrap rows say why; required rows say nothing.
                if ((row.gate == AdminGate::required) != row.exempt_reason.empty())
                {
                    return false;
                }
                if (i > 0 && kCommandTable[i - 1].priority >= row.priority)
                {
                    return false; // strictly increasing => unique and in table order
                }
                for (std::size_t j = 0; j < kCommandTable.size(); ++j)
                {
                    if (i == j)
                    {
                        continue;
                    }
                    const auto& other = kCommandTable[j];
                    if (row.name == other.name)
                    {
                        return false;
                    }
                    for (const auto alias : other.aliases)
                    {
                        if (alias == row.name)
                        {
                            return false;
                        }
                    }
                }
            }
            return true;
        }
    } // namespace detail

    static_assert(detail::table_is_consistent(),
        "kCommandTable: names/aliases must be unique, priorities strictly increasing, and exactly the non-required rows carry an exempt_reason");

    // The row whose name or alias is `token`; nullptr when none.
    [[nodiscard]] const CommandSpec* find_command(std::string_view token);
} // namespace kaarne::Cli
