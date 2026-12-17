// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CodexLaunchOverrides.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/Orchestrator/CodexHarness.hpp" // kKaarneMcpServerName

#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Orchestrator/CodexLaunchInstructions.hpp"
#include "kaarne/Orchestrator/CodexModels.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <string_view>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kaarne::Orchestrator
{
    namespace
    {
        // Characters that cannot travel safely inside a double-quoted argument
        // of `cmd.exe /d /s /c "..."` and the npm codex.cmd shim's `%*`, or
        // inside a TOML literal string (phase 4 §B3): ' ends the literal, "
        // ends the argument, % and ! are expanded by cmd even inside quotes, ^
        // is doubled by any CALL in a shim, < > | are illegal in Windows paths
        // anyway. & ( ) ; , = and spaces are inert inside the quotes (proven by
        // the codex_overrides: real cmd.exe argv-echo test).
        constexpr std::string_view kRejected = "'\"%!^<>|";

        [[nodiscard]] std::expected<std::string, std::string> toml_literal(std::string_view what, std::string_view value)
        {
            if (value.empty())
                return std::unexpected("the Codex launch override " + std::string(what) + " is empty");
            for (const char ch : value)
            {
                const auto byte = static_cast<unsigned char>(ch);
                if (byte < 0x20 || byte > 0x7E)
                    return std::unexpected("the Codex launch override " + std::string(what) + " \"" + std::string(value) +
                                           "\" contains a control or non-ASCII character, which cannot be passed safely through "
                                           "cmd.exe and the codex.cmd shim");
                if (kRejected.find(ch) != std::string_view::npos)
                    return std::unexpected("the Codex launch override " + std::string(what) + " \"" + std::string(value) +
                                           "\" contains '" + std::string(1, ch) +
                                           "', which cannot be passed safely through cmd.exe and the codex.cmd shim");
            }
            return "'" + std::string(value) + "'";
        }

        [[nodiscard]] bool bare_toml_key(std::string_view name)
        {
            if (name.empty())
                return false;
            for (const char ch : name)
            {
                const auto byte = static_cast<unsigned char>(ch);
                if (!(std::isalnum(byte) && byte < 0x80) && ch != '_' && ch != '-')
                    return false;
            }
            return true;
        }

        struct ExistingMcpSettings
        {
            std::set<std::string> server_keys;
            std::set<std::string> env_keys;
            std::vector<std::string> env_vars;
            bool env_vars_present = false;
        };

        [[nodiscard]] std::string_view trim_view(std::string_view text)
        {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            return text;
        }

        // Read just the Kaarne server keys needed to form a non-destructive
        // launch overlay. We intentionally do not deserialize/re-emit the
        // user's TOML: Codex's -c keys fill missing defaults, while existing
        // command/args/env/transport options remain owned by the file.
        [[nodiscard]] std::expected<ExistingMcpSettings, std::string> read_existing_mcp_settings(
            const std::filesystem::path& path)
        {
            ExistingMcpSettings settings;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return std::unexpected("could not read existing Codex config " + utf8_string(path));

            std::string table;
            std::string line;
            while (std::getline(in, line))
            {
                const auto trimmed = trim_view(line);
                if (trimmed.empty() || trimmed.front() == '#')
                    continue;
                if (trimmed.front() == '[')
                {
                    const auto close = trimmed.find(']');
                    if (close == std::string_view::npos)
                        continue;
                    table = std::string(trim_view(trimmed.substr(1, close - 1)));
                    continue;
                }
                const auto eq = trimmed.find('=');
                if (eq == std::string_view::npos)
                    continue;
                const auto key = trim_view(trimmed.substr(0, eq));
                const std::string_view table_view(table);
                const bool in_server_table = table_view.starts_with("mcp_servers.") && is_mcp_config_key(table_view.substr(12));
                const bool in_env_table = table_view.starts_with("mcp_servers.") && table_view.ends_with(".env") && table_view.size() > 16 &&
                    is_mcp_config_key(table_view.substr(12, table_view.size() - 16));
                if (in_server_table)
                {
                    const std::string key_text(key);
                    settings.server_keys.insert(key_text);
                    if (key == "env_vars")
                    {
                        settings.env_vars_present = true;
                        std::string value(trim_view(trimmed.substr(eq + 1)));
                        auto open_count = static_cast<int>(std::count(value.begin(), value.end(), '['));
                        auto close_count = static_cast<int>(std::count(value.begin(), value.end(), ']'));
                        while (open_count > close_count && std::getline(in, line))
                        {
                            value += "\n" + line;
                            open_count += static_cast<int>(std::count(line.begin(), line.end(), '['));
                            close_count += static_cast<int>(std::count(line.begin(), line.end(), ']'));
                        }

                        // env_vars is a TOML array of environment-variable
                        // names. Parse only that shape so malformed/unsupported
                        // owner configuration fails closed rather than silently
                        // dropping a custom forwarded variable.
                        bool in_string = false;
                        char quote = 0;
                        std::string name;
                        bool escaped = false;
                        bool saw_array = false;
                        auto push_name = [&]() -> bool {
                            if (name.empty())
                                return false;
                            const bool valid_first = std::isalpha(static_cast<unsigned char>(name.front())) || name.front() == '_';
                            if (!valid_first || !std::all_of(name.begin() + 1, name.end(), [](char c) {
                                    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                                }))
                                return false;
                            settings.env_vars.push_back(name);
                            name.clear();
                            return true;
                        };
                        for (std::size_t i = 0; i < value.size(); ++i)
                        {
                            const char c = value[i];
                            if (in_string)
                            {
                                if (quote == '"' && escaped)
                                {
                                    if (c != '"' && c != '\\')
                                        return std::unexpected("existing Codex env_vars in " + utf8_string(path) +
                                            " contains an unsupported escape; preserve it manually and retry");
                                    name.push_back(c);
                                    escaped = false;
                                }
                                else if (quote == '"' && c == '\\')
                                    escaped = true;
                                else if (c == quote)
                                {
                                    in_string = false;
                                    if (!push_name())
                                        return std::unexpected("existing Codex env_vars in " + utf8_string(path) +
                                            " must contain only environment-variable names");
                                }
                                else
                                    name.push_back(c);
                                continue;
                            }
                            if (c == '#')
                            {
                                const auto newline = value.find('\n', i);
                                if (newline == std::string::npos)
                                    break;
                                i = newline;
                                continue;
                            }
                            if (c == '\'' || c == '"')
                            {
                                in_string = true;
                                quote = c;
                                saw_array = true;
                            }
                            else if (c == '[' || c == ']' || c == ',' || std::isspace(static_cast<unsigned char>(c)))
                            {
                                if (c == '[') saw_array = true;
                                continue;
                            }
                            else
                                return std::unexpected("existing Codex env_vars in " + utf8_string(path) +
                                    " must be an array of strings");
                        }
                        if (in_string || !saw_array || open_count != close_count)
                            return std::unexpected("existing Codex env_vars in " + utf8_string(path) +
                                " is malformed; preserve it manually and retry");
                    }
                }
                else if (in_env_table)
                    settings.env_keys.insert(std::string(key));
            }
            if (in.bad())
                return std::unexpected("could not read existing Codex config " + utf8_string(path));
            return settings;
        }

        [[nodiscard]] bool kaarne_agents_section_is_available(std::filesystem::path directory)
        {
            if (directory.empty())
                return false;
            std::error_code ec;
            directory = std::filesystem::absolute(directory, ec);
            if (ec)
                return false;
            // Only the active agents-section key counts; a file without it gets the section injected.
            for (auto current = directory; !current.empty(); current = current.parent_path())
            {
                std::ifstream in(current / "AGENTS.md", std::ios::binary);
                if (in)
                {
                    std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (contents.size() <= 512 * 1024 && contents.find(SectionMarker::kAgentsVersionKey) != std::string::npos)
                        return true;
                }
                const auto parent = current.parent_path();
                if (parent == current)
                    break;
            }
            return false;
        }

        // The running executable (what the nested MCP server runs) -- the same
        // resolution provisioning uses for the file route (Worktree.cpp
        // resolve_kaarne_command, private to that file).
        [[nodiscard]] std::string own_kaarne_command()
        {
#ifdef _WIN32
            wchar_t self_path[MAX_PATH];
            const DWORD len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
            if (len == 0 || len == MAX_PATH)
                return std::string(Brand::kBinaryName); // The bare command is the new name
            return utf8_string(std::filesystem::path(std::wstring(self_path, len)));
#else
            return std::string(Brand::kBinaryName);
#endif
        }
    } // namespace

    const std::vector<std::string>& codex_kaarne_env_var_names()
    {
        // NAMES only. Codex forwards these from its own process env (where the
        // launch put them) to the nested Kaarne; no value is ever read here.
        static const std::vector<std::string> names = {
            "KAARNE_AGENT_SESSION_ID", "KAARNE_AGENT_ROLE", "KAARNE_DAEMON_URL", "KAARNE_DAEMON_TOKEN"};
        return names;
    }

    std::expected<std::vector<std::pair<std::string, std::string>>, std::string> codex_launch_override_assignments(
        const CodexMcpLaunchConfig& config)
    {
        std::vector<std::pair<std::string, std::string>> out;
        ExistingMcpSettings existing;
        const bool has_existing = !config.existing_config.empty();
        if (has_existing)
        {
            auto parsed = read_existing_mcp_settings(config.existing_config);
            if (!parsed)
                return std::unexpected(parsed.error());
            existing = std::move(*parsed);
            if (!existing.server_keys.contains("command") && existing.server_keys.contains("url"))
                return std::unexpected("existing Kaarne MCP config \"" + utf8_string(config.existing_config) +
                    "\" uses URL transport; a launched Codex session needs stdio transport to forward its Kaarne identity. "
                    "Keep the owner file unchanged and configure [mcp_servers." + std::string(kKaarneMcpServerName) +
                    "].command for stdio.");
        }
        // Derived from THE constant the receipt observer binds
        // to (make_session_harness), never a second literal.
        // The active key only. A table under the old
        // key is not read as the Kaarne server and the overlay never uses it.
        const std::string server = "mcp_servers." + std::string(kKaarneMcpServerName) + ".";

        // Existing owner transport/configuration is retained. The session
        // overlay fills only missing stdio defaults, merges env_vars names,
        // and intentionally overrides registered tool approval_mode values.
        if (!has_existing || !existing.server_keys.contains("command"))
        {
            auto command = toml_literal("command", config.command);
            if (!command)
                return std::unexpected(command.error());
            out.emplace_back(server + "command", *command);
        }
        if (!has_existing || !existing.server_keys.contains("cwd"))
        {
            auto cwd = toml_literal("working directory", config.project_root);
            if (!cwd)
                return std::unexpected(cwd.error());
            out.emplace_back(server + "cwd", *cwd);
        }
        if (!has_existing || !existing.server_keys.contains("startup_timeout_sec"))
            out.emplace_back(server + "startup_timeout_sec", std::to_string(kCodexKaarneStartupTimeoutSec));
        if (!has_existing || !existing.server_keys.contains("tool_timeout_sec"))
            out.emplace_back(server + "tool_timeout_sec", std::to_string(kCodexKaarneToolTimeoutSec));
        // The user's file may already hold the key: that one stays, and no second key is added.
        const auto has_env_key = [&](std::string_view suffix) {
            return has_existing && existing.env_keys.contains(std::string(Brand::kEnvPrefix) + std::string(suffix));
        };
        if (!has_env_key("PROJECT_ROOT"))
        {
            auto cwd = toml_literal("project root", config.project_root);
            if (!cwd)
                return std::unexpected(cwd.error());
            out.emplace_back(server + "env.KAARNE_PROJECT_ROOT", *cwd);
        }
        if (!config.repo_root.empty() && !has_env_key("REPO_ROOT"))
        {
            auto repo = toml_literal("repo root", config.repo_root);
            if (!repo)
                return std::unexpected(repo.error());
            out.emplace_back(server + "env.KAARNE_REPO_ROOT", *repo);
        }

        std::vector<std::string> names = existing.env_vars;
        for (const auto& required : codex_kaarne_env_var_names())
        {
            if (std::find(names.begin(), names.end(), required) == names.end())
                names.push_back(required);
        }
        std::string names_toml = "[";
        for (const auto& name : names)
        {
            if (names_toml.size() > 1)
                names_toml += ',';
            names_toml += "'" + name + "'";
        }
        names_toml += "]";
        out.emplace_back(server + "env_vars", names_toml);

        // Same normalization as the file route: sorted, de-duplicated.
        std::vector<std::string> tools = config.approved_tools;
        std::sort(tools.begin(), tools.end());
        tools.erase(std::unique(tools.begin(), tools.end()), tools.end());
        for (const auto& tool : tools)
        {
            if (!bare_toml_key(tool))
                return std::unexpected("the Kaarne tool name \"" + tool +
                                       "\" is not a bare TOML key and cannot be approved through a Codex launch override");
            out.emplace_back(server + "tools." + tool + ".approval_mode", "'approve'");
        }
        return out;
    }

    namespace
    {
        // The one string a session spawn receives for `spec` on this OS.
        // Windows: the CreateProcessW line. POSIX: the
        // string this function built before CommandSpec existed (the same
        // words without the cmd.exe host, each -c value in bare double
        // quotes) -- kept byte-for-byte while the agent session registry
        // still takes a string and the POSIX spawn is a stub; a POSIX
        // spawn of the spec execs posix_argv instead.
        [[nodiscard]] std::string session_command_line(const Platform::CommandSpec& spec)
        {
#ifdef _WIN32
            return Platform::native_command_line(spec);
#else
            Platform::CommandSpec legacy = spec;
            legacy.host = Platform::CommandHost::direct;
            return Platform::render_windows_command_line(legacy);
#endif
        }
    } // namespace

    std::expected<Platform::CommandSpec, std::string> codex_app_server_command_spec(const CodexMcpLaunchConfig& config)
    {
        auto assignments = codex_launch_override_assignments(config);
        if (!assignments)
            return std::unexpected(assignments.error());
        Platform::CommandSpec spec = codex_app_server_command_spec();
        for (const auto& [key, value] : *assignments)
        {
            spec.args.emplace_back("-c");
            spec.args.emplace_back(key + "=" + value, Platform::WindowsQuoting::always_wrap);
        }
        const std::string line = session_command_line(spec);
        if (line.size() > kCodexCommandLineMax)
            return std::unexpected("the Codex launch command line with the Kaarne overrides is " + std::to_string(line.size()) +
                                   " characters, over cmd.exe's limit of " + std::to_string(kCodexCommandLineMax));
        return spec;
    }

    std::expected<std::string, std::string> codex_app_server_command_line(const CodexMcpLaunchConfig& config)
    {
        auto spec = codex_app_server_command_spec(config);
        if (!spec)
            return std::unexpected(spec.error());
        return session_command_line(*spec);
    }

    CodexLaunchOverridesDecision decide_codex_launch_overrides(const std::filesystem::path& working_dir)
    {
        const auto found = find_codex_kaarne_mcp_config(working_dir);
        // A file declaring the Kaarne server is not proof that it carries the
        // current session's identity, daemon coordinates or the current
        // registry's full tool approvals. Layer the per-session values onto
        // every app-server launch instead of treating the presence of a
        // possibly stale/owner-authored file as complete configuration. This
        // is a Codex CLI override only: the user's TOML is never rewritten.
        return CodexLaunchOverridesDecision{.inject = true, .existing_config = found.path};
    }

    std::string codex_launch_overrides_notice(const std::filesystem::path& working_dir)
    {
        const auto dir = utf8_string(working_dir);
        const auto found = find_codex_kaarne_mcp_config(working_dir);
        if (found.found)
        {
            return "A Kaarne configuration was found in \"" + utf8_string(found.path) +
                   "\". Kaarne overlaid this session's identity forwarding and registered-tool approvals, filled only missing "
                   "stdio defaults, and preserved the file's existing transport and custom environment settings. "
                   "The overlay applies to this session only; "
                   "Kaarne wrote no Codex configuration into \"" + dir + "\".";
        }
        return "No Kaarne configuration was found in \"" + dir +
               "\" (no .codex/config.toml declaring [mcp_servers." + std::string(kKaarneMcpServerName) + "] there or above). Kaarne supplied the stdio MCP "
               "entry, identity forwarding and registered-tool approvals on this Codex session's launch command, for this "
               "session only, and supplies the managed AGENTS guidance only if no ancestor AGENTS.md already carries it. "
               "Kaarne wrote no Codex configuration into \"" + dir + "\".";
    }

    std::expected<CodexSessionLaunch, std::string> codex_session_launch(
        const std::filesystem::path& working_dir, const CodexMcpLaunchConfig& config)
    {
        auto effective_config = config;
        const auto decision = decide_codex_launch_overrides(working_dir);
        effective_config.existing_config = decision.existing_config;
        CodexSessionLaunch launch;
        if (!decision.inject)
        {
            launch.command = codex_app_server_command_spec();
            launch.command_line = codex_app_server_command_line();
            launch.directory_line = codex_launch_directory_warning(working_dir);
            return launch;
        }
        auto spec = codex_app_server_command_spec(effective_config);
        auto line = codex_app_server_command_line(effective_config);
        if (!spec || !line)
            return std::unexpected("Kaarne could not prepare this Codex session's MCP configuration: " +
                                   (spec ? line.error() : spec.error()) +
                                   ". Keep the owner TOML unchanged and correct the named config/launch condition before retrying.");
        launch.command = std::move(*spec);
        launch.command_line = std::move(*line);
        launch.overrides_injected = true;
        launch.instructions_injected = !kaarne_agents_section_is_available(working_dir);
        launch.directory_line = codex_launch_overrides_notice(working_dir);
        return launch;
    }

    std::expected<CodexSessionLaunch, std::string> codex_session_launch(const std::filesystem::path& working_dir)
    {
        CodexMcpLaunchConfig config;
        config.command = own_kaarne_command();
        config.project_root = utf8_string(working_dir);
        // The database the nested Kaarne opens stays THIS process's own (the
        // same KAARNE_REPO_ROOT > KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR chain
        // the launch routes already hand a quick-chat or foreign-repo child).
        config.repo_root = own_repo_root_env(
            brand_env("REPO_ROOT"), brand_env("PROJECT_ROOT"), getenv_string("CLAUDE_PROJECT_DIR"))
                               .value_or("");
        config.approved_tools = codex_approved_tool_names();
        return codex_session_launch(working_dir, config);
    }

    void apply_codex_launch_overrides_instructions(ResolvedLaunchInstructions& instructions, const CodexSessionLaunch& launch)
    {
        if (!launch.instructions_injected)
            return;
        const auto section = agentsmd_section_text();
        instructions.developer = instructions.developer.empty() ? section : instructions.developer + "\n\n" + section;
    }

    std::string codex_launch_overrides_transcript_line(const std::filesystem::path& working_dir)
    {
        return nlohmann::json{{"type", "kaarne_context_note"}, {"phase", "codex_launch_overrides"},
            {"text", codex_launch_overrides_notice(working_dir)}}
            .dump();
    }

    std::string codex_launch_overrides_log_line(std::string_view context, const std::filesystem::path& working_dir)
    {
        return "codex-launch-overrides " + std::string(context) + ": " + codex_launch_overrides_notice(working_dir);
    }
} // namespace kaarne::Orchestrator
