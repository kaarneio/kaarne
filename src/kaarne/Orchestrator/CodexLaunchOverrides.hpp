// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A Codex session gets the Kaarne MCP entry, its tool approvals and the identity
// env_vars NAMES as `-c` overrides on its own app-server command line, for that
// session only, whether or not a Kaarne config file exists. A file's presence
// does not guarantee current identity/daemon forwarding or registry approvals.
// The user's own config file itself is never edited by this launch route; provisioning's
// file route remains unchanged.
//
// Every Codex SESSION spawn (dashboard launch, MCP launch tool, resume,
// interrupt-respawn) takes its line from codex_session_launch(); only the
// model/list probes keep the constant codex_app_server_command_line() from
// CodexLaunchInstructions.hpp (a probe must not start the Kaarne MCP server).

#include "kaarne/Orchestrator/LaunchInstructions.hpp"
#include "kaarne/Platform/Process.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    // The per-session entry. Values only -- never a credential: the daemon
    // token and the session identity reach the nested Kaarne through the Codex
    // process env, forwarded by NAME (env_vars).
    struct CodexMcpLaunchConfig
    {
        std::string command;                     // the Kaarne executable the nested MCP server runs
        std::string project_root;                // cwd and env.KAARNE_PROJECT_ROOT
        std::string repo_root;                   // env.KAARNE_REPO_ROOT; omitted when empty (file-route rule)
        std::vector<std::string> approved_tools; // codex_approved_tool_names() -- the approved list, never hand-kept
        std::filesystem::path existing_config;   // optional user TOML to preserve/merge runtime settings from
    };

    // The same values write_codex_config_stdio emits for the file route
    // (KaarneInitMcpJson.cpp); the codex_overrides: drift test writes that file
    // and compares, key by key.
    inline constexpr int kCodexKaarneStartupTimeoutSec = 60;
    inline constexpr int kCodexKaarneToolTimeoutSec = 1800;
    // cmd.exe's own command-line limit; a longer line is refused, never cut.
    inline constexpr std::size_t kCodexCommandLineMax = 8191;
    [[nodiscard]] const std::vector<std::string>& codex_kaarne_env_var_names();

    // (dotted key, TOML value text) in emission order, e.g.
    // {"mcp_servers.kaarne.command", "'D:\\kaarne\\kaarne.exe'"}. String values are
    // TOML LITERAL strings (single quotes: backslashes stay literal, no double
    // quote ever appears inside a value). Error = a value that cannot be quoted
    // safely through `cmd.exe /d /s /c "..."` + the npm codex.cmd shim:
    // ' " % ! ^ < > |, a control character, a non-ASCII byte, an empty
    // command/project root, or a tool name that is not a bare TOML key.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, std::string>
        codex_launch_override_assignments(const CodexMcpLaunchConfig& config);

    // The app-server argv with one `-c` `<key>=<value>` pair per assignment
    // (codex_app_server_command_spec() plus the
    // overrides; each value is always wrapped in bare quotes on Windows).
    // Error = an assignment error or a line longer than kCodexCommandLineMax.
    [[nodiscard]] std::expected<Platform::CommandSpec, std::string> codex_app_server_command_spec(const CodexMcpLaunchConfig& config);

    // The same line as one string (the agent session registry still takes a
    // string). Windows: cmd.exe /d /s /c "codex app-server --listen stdio:// -c "..." ..."
    // (/s strips exactly the outer pair). POSIX: today's `codex app-server
    // --listen stdio:// -c "..."` string, unchanged until the registry takes
    // the CommandSpec. Error = as codex_app_server_command_spec.
    [[nodiscard]] std::expected<std::string, std::string> codex_app_server_command_line(const CodexMcpLaunchConfig& config);

    // THE decision: always overlay the current session's Kaarne configuration
    // on its Codex app-server command. `existing_config`, when present, is the
    // user's own file whose contents are left untouched.
    struct CodexLaunchOverridesDecision
    {
        bool inject = false;
        std::filesystem::path existing_config;
    };
    [[nodiscard]] CodexLaunchOverridesDecision decide_codex_launch_overrides(const std::filesystem::path& working_dir);

    // The loud text (launch warning, transcript note, server.log line).
    [[nodiscard]] std::string codex_launch_overrides_notice(const std::filesystem::path& working_dir);

    // What a Codex session spawn site needs. `directory_line` is the visible
    // launch line for this directory: the session-only overlay notice.
    struct CodexSessionLaunch
    {
        std::string command_line;
        // The same command as its CommandSpec (what
        // `command_line` renders), for the argv-only daemon proxy.
        Platform::CommandSpec command;
        bool overrides_injected = false;
        bool instructions_injected = false;
        std::optional<std::string> directory_line;
    };

    // The ONE function every Codex session spawn calls. Builds the config from
    // this process (its own executable, own_repo_root_env, the published tool
    // names) and overlays it for this app-server session.
    // Error = the launch must be refused with that reason.
    [[nodiscard]] std::expected<CodexSessionLaunch, std::string> codex_session_launch(const std::filesystem::path& working_dir);

    // Same, with an explicit config (hermetic tests; codex_session_launch
    // calls it with the process-derived one).
    [[nodiscard]] std::expected<CodexSessionLaunch, std::string> codex_session_launch(
        const std::filesystem::path& working_dir, const CodexMcpLaunchConfig& config);

    // Injected sessions read no AGENTS.md: the managed Kaarne section rides
    // thread/start|resume developerInstructions, after the resolver's own text.
    void apply_codex_launch_overrides_instructions(ResolvedLaunchInstructions& instructions, const CodexSessionLaunch& launch);

    // A transcript line (Kaarne-native kaarne_context_note, phase
    // "codex_launch_overrides") and the server.log line for `context`
    // (e.g. "POST /api/agent-sessions session=<id>").
    [[nodiscard]] std::string codex_launch_overrides_transcript_line(const std::filesystem::path& working_dir);
    [[nodiscard]] std::string codex_launch_overrides_log_line(std::string_view context, const std::filesystem::path& working_dir);
} // namespace kaarne::Orchestrator
