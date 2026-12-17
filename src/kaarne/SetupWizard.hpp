// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// `kaarne setup` — the install story's intelligence lives here, in the
// binary, not in install.ps1/install.sh (which stay thin bootstrappers).
// This file is the orchestrator; the actual write logic it drives already
// exists elsewhere and is reused, not duplicated:
// ClaudeMdSection.hpp for the CLAUDE.md block,
// KaarneInitHooks.hpp for .claude/settings.json, KaarneInitMcpJson.hpp for
// .mcp.json.
//
// Only the two pieces below are exposed as free functions rather than kept
// static to SetupWizard.cpp: they're the parts with real logic worth
// testing in isolation (state detection, and the live GET /api/me probe's
// no_principals-vs-auth-failure distinction) — everything else in
// run_setup is argument parsing, prompts, and calls into already-tested
// primitives, the same "the CLI entry point itself isn't unit tested, the
// functions it calls are" split AdminCli.cpp's run_backup/backup_database
// already established.

#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/ModelHost/Detect.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace kaarne
{
    // What the wizard detects before asking
    // anything. Booleans/optionals throughout rather than an exhaustive
    // struct of parsed content: detect_setup_state's job is "what's here,"
    // not re-parsing what ClaudeMdSection/KaarneInitHooks's own detection
    // already does better (claude_md_block_version reuses
    // detect_claudemd_section directly).
    struct SetupDetectedState
    {
        bool binary_on_path = false;
        bool mcp_json_exists = false;
        bool claude_md_exists = false;
        bool claude_md_block_present = false;
        std::optional<int> claude_md_block_version;
        // How many generated sections the file has (detect_claudemd_section's section_count).
        int claude_md_section_count = 0;
        // The whole reading (lines of the section, an older binary's prefix, further sections, a refusal).
        ClaudeMdDetection claude_md_section;
        bool agents_md_exists = false;
        // AGENTS.md's generated section, read for doctor only (setup never modifies AGENTS.md).
        ClaudeMdDetection agents_md_section;
        bool claude_settings_exists = false;
        bool claude_settings_has_kaarne_hooks = false;
        bool is_git_repo = false;
        // Windows-only signal (WSL availability);
        // always false on non-Windows builds — not
        // "unknown," genuinely not applicable there.
        bool wsl_available = false;
    };

    // Real (light) filesystem/PATH probing under `project_root` — existence
    // checks and small reads only, no writes. `mcp_json_path`/
    // `claude_md_path`/`claude_settings_path` default to the conventional
    // locations under `project_root` when empty, but are accepted
    // explicitly so a test (or a caller with --mcp-json/--claude-md
    // overrides) can point them at a temp fixture instead.
    [[nodiscard]] SetupDetectedState detect_setup_state(
        const std::string& project_root, const std::string& mcp_json_path = {}, const std::string& claude_md_path = {},
        const std::string& claude_settings_path = {});

    // The client-role live probe: GET /api/me against
    // `server_url` with `token` as a bearer credential, BEFORE the wizard
    // writes anything — distinguishes "fresh server, no principals minted
    // yet" (run the bootstrap commands) from "wrong/revoked token" (fix
    // the token), as ApiRoutes.cpp's real /api/me handler already
    // implements.
    enum class ClientProbeOutcome
    {
        Ok,                 // 200 — reachable, token valid
        NoPrincipals,       // 401 code="no_principals" — fresh server
        AuthFailed,         // 401 (or 403) with any other/no code — bad token
        Unreachable,        // connection itself failed
        UnexpectedResponse, // reached the server, got something else entirely
    };
    struct ClientProbeResult
    {
        ClientProbeOutcome outcome;
        std::string detail; // human-readable, printed by the wizard as-is
        std::string principal_slug; // only set when outcome == Ok
    };
    [[nodiscard]] ClientProbeResult probe_client_connection(const std::string& server_url, const std::string& token);

    // `--role` is a comma list of the five
    // combinable roles. model-host: run_setup runs the model-host detect, shows
    // the report and writes a starter model-host.json behind a dry-run diff and consent.
    struct SetupRoles
    {
        bool local = false;
        bool client = false;
        bool server = false;
        bool dashboard = false;
        bool model_host = false;
        [[nodiscard]] bool any() const { return local || client || server || dashboard || model_host; }
        // local and client both write the MCP client config (in different shapes).
        [[nodiscard]] bool writes_client_config() const { return local || client; }
    };
    // "local", "client,dashboard", "server,dashboard,model-host" ... Whitespace around names is
    // ignored. Errors (named, never a guess): empty list / empty element, an unknown name, a
    // duplicate, and local together with client (two incompatible .mcp.json shapes).
    [[nodiscard]] std::expected<SetupRoles, std::string> parse_setup_roles(const std::string& text);

    // The server role's "what to run next" text: the real sequence (--add-principal once, the
    // roots, `--detach --port N`, `--stop`). Pure; run_setup prints it. `windows` picks the
    // daemon-control flags (--detach/--stop are Windows-only) vs the systemd --user commands.
    [[nodiscard]] std::string server_next_steps_text(int port, bool windows, const std::string& unit_path);

    // Linux unit (a --user unit). Pure: fills EVERY @KAARNE_*@ placeholder of
    // `template_text` from `values`; errors (and writes nothing) if a placeholder has no value, a
    // value is empty or contains a newline, a double quote or a backslash, or a placeholder is
    // left over. A '%' in a value is escaped to '%%' (systemd specifier syntax).
    struct SystemdUnitValues
    {
        std::string exec_path;
        std::string working_dir;
        std::string http_port;
        std::string http_bind;
        std::string project_root;
        // @KAARNE_REPO_ROOT@: what the unit writes as KAARNE_REPO_ROOT. It holds the data
        // root that the shell CLI resolves, so the service daemon opens the CLI's database even with
        // KAARNE_PROJECT_ROOT set (REPO_ROOT outranks it, ProjectRoot.hpp).
        std::string data_root;
    };
    // The values `kaarne setup --role server` fills the unit with. data_root is THIS process's
    // resolve_data_root_from_env().holder (setup runs as a shell CLI, with the user's environment), in the
    // generic ('/') form. Every other field is taken as given.
    [[nodiscard]] SystemdUnitValues systemd_unit_values(
        std::string exec_path, std::string working_dir, std::string http_port, std::string http_bind, std::string project_root);
    [[nodiscard]] std::expected<std::string, std::string> fill_systemd_unit(const std::string& template_text, const SystemdUnitValues& values);
    // The conventional user-unit path: <home>/.config/systemd/user/kaarned.service.
    [[nodiscard]] std::filesystem::path default_user_unit_path(const std::filesystem::path& home);
    // fill + write to exactly `confirmed_path` (parent directories created). Never touches anything
    // else and never runs systemctl.
    [[nodiscard]] std::expected<void, std::string> write_systemd_unit(
        const std::string& template_text, const SystemdUnitValues& values, const std::filesystem::path& confirmed_path);

    // Dashboard role: kaarne-desktop.json lives beside the desktop shell. has_desktop_shell is true
    // when kaarne-desktop(.exe) is in `dir`; write_desktop_config sets {"serverUrl": url} in
    // <dir>/kaarne-desktop.json, keeping any other keys already there.
    [[nodiscard]] bool has_desktop_shell(const std::filesystem::path& dir);
    [[nodiscard]] std::expected<void, std::string> write_desktop_config(const std::filesystem::path& config_path, const std::string& server_url);

    // `kaarne setup`'s entry point — the process exit code. See
    // SetupWizard.cpp's own top-of-file comment for the full flag surface
    // (both an interactive flow, prompting over stdin for anything not
    // given as a flag, and a fully non-interactive `--yes` + flags path
    // are supported).
    [[nodiscard]] int run_setup(const std::vector<std::string>& args);

    // Test seams for run_setup (model-host role): the detect options the model-host role
    // runs ModelHost::detect with. Empty = this machine (ModelHost::environment_options()); a test passes
    // scratch folders and dead URLs so nothing real is probed or started.
    struct SetupSeams
    {
        std::optional<ModelHost::DetectOptions> detect_options;
    };
    [[nodiscard]] int run_setup(const std::vector<std::string>& args, const SetupSeams& seams);

    // `kaarne claudemd`'s entry point:
    // prints the current <kaarne>...</kaarne> block to stdout, so main.cpp
    // can dispatch to it with no Claude-specific knowledge of its own —
    // just this one generic call. The block's install-scope
    // `{{name}}` macros are expanded from the registered repo owning the
    // directory (cwd, or --path DIR; or an explicit --workspace WS [--repo KEY]
    // with no database lookup); refuses (exit 1) naming the macro it cannot
    // fill. `--raw` prints the unexpanded template, byte-for-byte
    // claudemd_section_text(). Unknown flag: exit 2.
    [[nodiscard]] int run_claudemd(const std::vector<std::string>& args = {});

    namespace Storage
    {
        class Database;
    }

    // The database half of run_claudemd / run_setup's install scope: the registered repo owning
    // `target` (a linked worktree resolves to its primary) fills ctx.workspace, ctx.repo, ctx.repo_root
    // and ctx.workspace_name. A repo bound to a workspace is named LIVE --
    // that workspace's slug and the repo's repo_key -- never by the slug frozen in its root_path; a repo
    // with no workspace falls back to parsing its root_path. Leaves ctx untouched when no repo owns target.
    void install_scope_from_database(Storage::Database& db, const std::filesystem::path& target, InstallContext& ctx);
} // namespace kaarne
