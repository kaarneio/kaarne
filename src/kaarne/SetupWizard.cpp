// SPDX-License-Identifier: AGPL-3.0-or-later
// `kaarne setup` (the install wizard) — flag surface:
//
//   kaarne setup [--yes] [--role ROLE[,ROLE...]]   (local|client|server|dashboard|model-host)
//               [--project-root PATH] [--command CMD]
//               [--url URL] [--token TOKEN] [--token-env NAME]
//               [--workspace WS] [--repo KEY] [--port N]
//               [--unit-path PATH] [--unit-template PATH] [--desktop-dir DIR]
//               [--mcp-json PATH] [--claude-md PATH] [--claude-settings PATH]
//               [--no-mcp-json] [--no-claude-md] [--no-hooks]
//               [--seed-profiles] [--seed-briefs] [--profiles-dir DIR] [--briefs-dir DIR]
//               [--model-kind ollama|llama_server] [--model NAME|PATH] [--context-tokens N] [--model-host-config PATH]
//               [--storage sqlite|postgres] [--dsn DSN] [--schema NAME] [--password-env NAME]
//
// `--yes` is the non-interactive switch (Q: "your call on which to build
// first" — both are built here): anything not resolvable from a flag under
// `--yes` is a hard error naming the missing flag, rather than guessing.
// Without `--yes`, anything not given as a flag is asked for over stdin —
// `--role`/`--url`/`--token` prompt directly; the CLAUDE.md/hooks/.mcp.json
// writes each show a dry-run preview and ask for per-integration consent
// before touching disk.
//
// Reuses rather than duplicates: ClaudeMdSection.hpp for the <kaarne> block,
// KaarneInitHooks.hpp's write_claude_settings_hooks for .claude/settings.json,
// KaarneInitMcpJson.hpp for .mcp.json — this file is the orchestrator, not a
// second implementation of any of the three.
//
// For the local/server roles a seed step offers
// "seed default profiles into <workspace>" (AdminCli.hpp run_import_profiles, skip-existing,
// dry-run diff first) and "copy briefs into <project>/.kaarne/briefs/" (never overwrites a file).
// Both are consent-gated; under --yes they run only with the explicit --seed-profiles /
// --seed-briefs flags, never on a guess.

#include "kaarne/SetupWizard.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/AdminCli.hpp"
#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/KaarneInitHooks.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/ModelHost/Detect.hpp"
#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Utf8Path.hpp"

// Same MSVC /W4 C4127 accommodation as every other httplib.h consumer in
// this codebase (see KaarneIndexRemote.cpp's own comment).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <array>
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <vector>

namespace kaarne
{
    namespace
    {
        // The wizard's message prefix is the brand name, never a literal.
        const std::string kSetupPrefix = std::string(Brand::kProductName) + " setup: ";

        [[nodiscard]] std::string read_file_or_empty(const std::filesystem::path& path, bool& exists_out)
        {
            std::error_code ec;
            exists_out = std::filesystem::exists(path, ec) && !ec;
            if (!exists_out)
            {
                return {};
            }
            std::ifstream in(path, std::ios::binary);
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
        }

        [[nodiscard]] bool path_has_kaarne_binary()
        {
            const auto path_env = getenv_string("PATH");
            if (!path_env)
            {
                return false;
            }
#ifdef _WIN32
            constexpr char kSep = ';';
            const std::string extension = ".exe";
#else
            constexpr char kSep = ':';
            const std::string extension;
#endif
            const std::array<std::string, 1> exe_names = {std::string(Brand::kBinaryName) + extension};
            std::size_t start = 0;
            while (start <= path_env->size())
            {
                const auto end = path_env->find(kSep, start);
                const std::string dir = path_env->substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (!dir.empty())
                {
                    for (const std::string& exe_name : exe_names)
                    {
                        std::error_code ec;
                        if (std::filesystem::exists(std::filesystem::path(dir) / exe_name, ec) && !ec)
                        {
                            return true;
                        }
                    }
                }
                if (end == std::string::npos)
                {
                    break;
                }
                start = end + 1;
            }
            return false;
        }

        [[nodiscard]] bool wsl_available_check()
        {
#ifdef _WIN32
            const auto system_root = getenv_string("SystemRoot").value_or("C:\\Windows");
            std::error_code ec;
            if (std::filesystem::exists(std::filesystem::path(system_root) / "System32" / "wsl.exe", ec) && !ec)
            {
                return true;
            }
            ec.clear();
            // 64-bit Windows redirects a 32-bit process's System32 to
            // SysWOW64; Sysnative is the escape hatch back to the real
            // 64-bit System32 where wsl.exe actually lives.
            return std::filesystem::exists(std::filesystem::path(system_root) / "Sysnative" / "wsl.exe", ec) && !ec;
#else
            return false;
#endif
        }

        [[nodiscard]] bool settings_has_kaarne_hooks(const std::string& content)
        {
            auto config = nlohmann::json::parse(content, nullptr, false);
            if (config.is_discarded() || !config.contains("hooks") || !config.at("hooks").is_object())
            {
                return false;
            }
            for (const auto& [event, groups] : config.at("hooks").items())
            {
                (void)event;
                if (!groups.is_array())
                {
                    continue;
                }
                for (const auto& group : groups)
                {
                    if (!group.is_object() || !group.contains("hooks") || !group.at("hooks").is_array())
                    {
                        continue;
                    }
                    for (const auto& hook : group.at("hooks"))
                    {
                        if (hook.is_object() && is_mcp_config_key(hook.value("server", "")))
                        {
                            return true;
                        }
                    }
                }
            }
            return false;
        }
    } // namespace

    SetupDetectedState detect_setup_state(
        const std::string& project_root, const std::string& mcp_json_path_in, const std::string& claude_md_path_in,
        const std::string& claude_settings_path_in)
    {
        SetupDetectedState state;
        const std::filesystem::path root{project_root};
        const std::filesystem::path mcp_json_path = mcp_json_path_in.empty() ? root / ".mcp.json" : std::filesystem::path(mcp_json_path_in);
        const std::filesystem::path claude_md_path = claude_md_path_in.empty() ? root / "CLAUDE.md" : std::filesystem::path(claude_md_path_in);
        const std::filesystem::path claude_settings_path =
            claude_settings_path_in.empty() ? root / ".claude" / "settings.json" : std::filesystem::path(claude_settings_path_in);

        state.binary_on_path = path_has_kaarne_binary();

        std::error_code ec;
        state.mcp_json_exists = std::filesystem::exists(mcp_json_path, ec) && !ec;

        bool claude_md_exists = false;
        const std::string claude_md_content = read_file_or_empty(claude_md_path, claude_md_exists);
        state.claude_md_exists = claude_md_exists;
        const auto detection = detect_claudemd_section(claude_md_content, claude_md_exists);
        state.claude_md_block_present = detection.block_present;
        state.claude_md_block_version = detection.existing_version;
        state.claude_md_section_count = detection.section_count;
        state.claude_md_section = detection;

        // AGENTS.md is read (never written by setup) so doctor can report an old generated section.
        bool agents_md_exists = false;
        const std::string agents_md_content = read_file_or_empty(root / "AGENTS.md", agents_md_exists);
        state.agents_md_exists = agents_md_exists;
        state.agents_md_section = detect_agentsmd_section(agents_md_content, agents_md_exists);

        bool settings_exists = false;
        const std::string settings_content = read_file_or_empty(claude_settings_path, settings_exists);
        state.claude_settings_exists = settings_exists;
        state.claude_settings_has_kaarne_hooks = settings_exists && settings_has_kaarne_hooks(settings_content);

        ec.clear();
        state.is_git_repo = std::filesystem::exists(root / ".git", ec) && !ec;

        state.wsl_available = wsl_available_check();

        return state;
    }

    ClientProbeResult probe_client_connection(const std::string& server_url, const std::string& token)
    {
        httplib::Client client(server_url);
        // httplib::Client(url) leaves its impl null for a URL it
        // cannot use (port 0 / out of range / non-numeric); every setter and
        // request on such a client dereferences that null (SIGSEGV). The URL is
        // typed by the operator, so answer Unreachable instead of crashing.
        if (!client.is_valid())
        {
            return {ClientProbeOutcome::Unreachable, "invalid server URL \"" + server_url + "\"", {}};
        }
        client.set_connection_timeout(5);
        client.set_read_timeout(10);
        client.set_write_timeout(10);

        auto res = client.Get("/api/me", httplib::Headers{{"Authorization", "Bearer " + token}});
        if (!res)
        {
            return {ClientProbeOutcome::Unreachable, "could not reach " + server_url + ": " + httplib::to_string(res.error()), {}};
        }

        auto body = nlohmann::json::parse(res->body, nullptr, false);
        if (res->status == 200)
        {
            const std::string slug =
                (!body.is_discarded() && body.contains("slug") && body.at("slug").is_string()) ? body.at("slug").get<std::string>() : std::string{};
            return {ClientProbeOutcome::Ok, slug.empty() ? "connected." : ("connected as \"" + slug + "\"."), slug};
        }

        std::string code;
        if (!body.is_discarded() && body.contains("error") && body.at("error").is_object() && body.at("error").contains("code") &&
            body.at("error").at("code").is_string())
        {
            code = body.at("error").at("code").get<std::string>();
        }

        // The Screen 0 bootstrap contract, checked here exactly as
        // ApiRoutes.cpp's authenticate_api_bearer produces it — a fresh
        // server with zero principals answers 401/no_principals BEFORE it
        // ever looks at the token, so this is distinguishable from an
        // ordinary bad-token 401 by the error code alone.
        if (res->status == 401 && code == "no_principals")
        {
            return {ClientProbeOutcome::NoPrincipals,
                "the server has no principals yet — mint one on the server with `" + Brand::brand_command("--add-principal <slug> --admin`, then re-run setup"), {}};
        }
        if (res->status == 401 || res->status == 403)
        {
            return {ClientProbeOutcome::AuthFailed,
                "the server rejected the token (HTTP " + std::to_string(res->status) + (code.empty() ? "" : (", code=" + code)) +
                    ") — check the token and try again",
                {}};
        }
        return {ClientProbeOutcome::UnexpectedResponse, "the server responded with an unexpected HTTP " + std::to_string(res->status), {}};
    }

    std::expected<SetupRoles, std::string> parse_setup_roles(const std::string& text)
    {
        SetupRoles roles;
        std::set<std::string> seen;
        std::size_t start = 0;
        for (;;)
        {
            const auto comma = text.find(',', start);
            std::string name = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            const auto first = name.find_first_not_of(" \t");
            const auto last = name.find_last_not_of(" \t");
            name = first == std::string::npos ? std::string{} : name.substr(first, last - first + 1);
            if (name.empty())
            {
                return std::unexpected(
                    std::string("--role has an empty entry (expected a comma list of local, client, server, dashboard, model-host)"));
            }
            if (!seen.insert(name).second)
            {
                return std::unexpected("--role names \"" + name + "\" twice");
            }
            if (name == "local")
            {
                roles.local = true;
            }
            else if (name == "client")
            {
                roles.client = true;
            }
            else if (name == "server")
            {
                roles.server = true;
            }
            else if (name == "dashboard")
            {
                roles.dashboard = true;
            }
            else if (name == "model-host")
            {
                roles.model_host = true;
            }
            else
            {
                return std::unexpected("--role must be a comma list of local, client, server, dashboard, model-host (got \"" + name + "\")");
            }
            if (comma == std::string::npos)
            {
                break;
            }
            start = comma + 1;
        }
        if (roles.local && roles.client)
        {
            return std::unexpected(
                std::string("--role local and client cannot be combined (local spawns kaarne directly, client connects to a server)"));
        }
        return roles;
    }

    std::string server_next_steps_text(int port, bool windows, const std::string& unit_path)
    {
        const std::string port_text = std::to_string(port);
        std::ostringstream out;
        out << "  Server — run these in order:\n"
            << "    1. Mint the first principal (the token is printed ONCE — copy it now; clients and the dashboard sign in with it):\n"
            << "         " + Brand::brand_command("--add-principal <slug> --admin\n")
            << "    2. Optional: see or change where builds, caches and worktrees live:\n"
            << "         " + Brand::brand_command("--show-roots\n")
            << "         " + Brand::brand_command("--set-root <build|cache|worktrees> <path>\n");
        if (windows)
        {
            out << "    3. Start the daemon, detached from this terminal (closing the terminal does not stop it):\n"
                << "         " + Brand::brand_command("--detach --port ") << port_text << "\n"
                << "    4. Stop it cleanly when you need to:\n"
                << "         " + Brand::brand_command("--stop --port ") << port_text << "\n";
        }
        else
        {
            const std::string unit = unit_path.empty() ? "~/.config/systemd/user/kaarned.service" : unit_path;
            out << "    3. Load and start the user unit (" << unit << "; setup never runs systemctl for you):\n"
                << "         systemctl --user daemon-reload\n"
                << "         systemctl --user enable --now kaarned\n"
                << "       Optional, to keep it running after you log out:  loginctl enable-linger \"$USER\"\n"
                << "    4. Stop it when you need to:\n"
                << "         systemctl --user stop kaarned\n"
                // The same detach/stop as Windows, for a machine without a
                // user systemd. Never both: the unit runs the daemon in the foreground.
                << "       Without a user systemd (a container, WSL without systemd), instead of 3-4:\n"
                << "         " + Brand::brand_command("--detach --port ") << port_text << "\n"
                << "         " + Brand::brand_command("--stop --port ") << port_text << "\n";
        }
        out << "  The daemon listens on 127.0.0.1:" << port_text
            << " by default; set KAARNE_HTTP_BIND to open it to the LAN once a principal exists.\n";
        return out.str();
    }

    SystemdUnitValues systemd_unit_values(
        std::string exec_path, std::string working_dir, std::string http_port, std::string http_bind, std::string project_root)
    {
        // The unit's KAARNE_PROJECT_ROOT alone made the daemon open <project>/.kaarne/kaarne.db while the
        // shell CLI (no project variable) opened the default one, so a CLI-minted token got 401. Pin the root the CLI
        // resolves; KAARNE_REPO_ROOT outranks KAARNE_PROJECT_ROOT in the database resolver (ProjectRoot.hpp).
        const std::u8string generic = path_from_utf8(resolve_data_root_from_env().holder).generic_u8string();
        std::string data_root(generic.begin(), generic.end());
        return {std::move(exec_path), std::move(working_dir), std::move(http_port), std::move(http_bind), std::move(project_root),
            std::move(data_root)};
    }

    std::expected<std::string, std::string> fill_systemd_unit(const std::string& template_text, const SystemdUnitValues& values)
    {
        // The shipped template names its placeholders @KAARNE_...@; any other @KAARNE_...@ placeholder is left
        // over and refused below.
        const std::pair<const char*, const std::string*> table[] = {
            {"@KAARNE_EXEC_PATH@", &values.exec_path},
            {"@KAARNE_WORKING_DIR@", &values.working_dir},
            {"@KAARNE_HTTP_PORT@", &values.http_port},
            {"@KAARNE_HTTP_BIND@", &values.http_bind},
            {"@KAARNE_PROJECT_ROOT@", &values.project_root},
            {"@KAARNE_REPO_ROOT@", &values.data_root},
        };
        std::string out = template_text;
        for (const auto& [placeholder, value] : table)
        {
            if (value->empty())
            {
                return std::unexpected(std::string("no value for unit placeholder ") + placeholder);
            }
            if (value->find_first_of("\n\r\"\\") != std::string::npos)
            {
                return std::unexpected(std::string("the value for ") + placeholder +
                                       " contains a newline, quote or backslash, which a unit file cannot hold safely: " + *value);
            }
            std::string escaped;
            for (const char c : *value)
            {
                escaped += c;
                if (c == '%')
                {
                    escaped += '%'; // systemd specifier syntax
                }
            }
            const std::string needle = placeholder;
            for (auto pos = out.find(needle); pos != std::string::npos; pos = out.find(needle, pos + escaped.size()))
            {
                out.replace(pos, needle.size(), escaped);
            }
        }
        // A leftover is a placeholder this build does not know how to fill (template/version skew).
        // Checked on the template, not the output: a filled value may legitimately contain "@KAARNE_".
        for (const std::string_view prefix : {"@KAARNE_"})
        {
            for (auto pos = template_text.find(prefix); pos != std::string::npos; pos = template_text.find(prefix, pos + 1))
            {
                const auto end = template_text.find('@', pos + 1);
                if (end == std::string::npos || template_text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_", pos + 1) != end)
                {
                    continue;
                }
                const std::string token = template_text.substr(pos, end - pos + 1);
                const bool known =
                    std::any_of(std::begin(table), std::end(table), [&](const auto& entry) { return token == entry.first; });
                if (!known)
                {
                    return std::unexpected("the unit template has an unknown placeholder " + token);
                }
            }
        }
        return out;
    }

    std::filesystem::path default_user_unit_path(const std::filesystem::path& home)
    {
        return home / ".config" / "systemd" / "user" / "kaarned.service";
    }

    std::expected<void, std::string> write_systemd_unit(
        const std::string& template_text, const SystemdUnitValues& values, const std::filesystem::path& confirmed_path)
    {
        auto filled = fill_systemd_unit(template_text, values);
        if (!filled)
        {
            return std::unexpected(filled.error());
        }
        std::error_code ec;
        std::filesystem::create_directories(confirmed_path.parent_path(), ec);
        std::ofstream out(confirmed_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected("could not write " + confirmed_path.string());
        }
        out << *filled;
        out.flush();
        if (!out)
        {
            return std::unexpected("could not write " + confirmed_path.string());
        }
        return {};
    }

    bool has_desktop_shell(const std::filesystem::path& dir)
    {
        // Either extension, on any OS (no OS #ifdef: PLATFORM-LINT's allow-list only shrinks). New spelling only.
        std::error_code ec;
        for (const std::string_view name : Brand::kDesktopShellFileNames)
        {
            ec.clear();
            if (std::filesystem::is_regular_file(dir / name, ec) && !ec)
            {
                return true;
            }
        }
        return false;
    }

    namespace
    {
        // Windows uses '\\' as its preferred path separator; asking that instead of an OS #ifdef keeps this file
        // inside PLATFORM-LINT's shrinking allow-list.
        [[nodiscard]] bool host_is_windows()
        {
            return std::filesystem::path::preferred_separator == '\\';
        }
    } // namespace

    std::expected<void, std::string> write_desktop_config(const std::filesystem::path& config_path, const std::string& server_url)
    {
        nlohmann::json config = nlohmann::json::object();
        bool exists = false;
        const std::string before = read_file_or_empty(config_path, exists);
        if (exists && !before.empty())
        {
            auto parsed = nlohmann::json::parse(before, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                return std::unexpected(config_path.string() + " exists but is not a JSON object; fix or remove it first");
            }
            config = std::move(parsed);
        }
        config["serverUrl"] = server_url;
        std::error_code ec;
        std::filesystem::create_directories(config_path.parent_path(), ec);
        std::ofstream out(config_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected("could not write " + config_path.string());
        }
        out << config.dump(2) << "\n";
        return {};
    }

    namespace
    {
        struct SetupArgs
        {
            bool yes = false;
            std::string role;
            int port = 8779;
            std::string unit_path;
            std::string unit_template;
            std::string desktop_dir;
            std::string project_root;
            std::string command = std::string(Brand::kBinaryName);
            std::string url;
            std::string token;
            std::string token_env = "KAARNE_TOKEN";
            std::string workspace;
            std::string repo;
            std::string mcp_json_path;
            std::string claude_md_path;
            std::string claude_settings_path;
            bool no_mcp_json = false;
            bool no_claude_md = false;
            bool no_hooks = false;
            bool force = false;
            bool seed_profiles = false;
            bool seed_briefs = false;
            std::string profiles_dir;
            std::string briefs_dir;
            std::string model_kind;
            std::string model;
            int context_tokens = 8192;
            std::string model_host_config;
            // The Storage step's flags. Empty = not given.
            std::string storage;
            std::string storage_dsn;
            std::string storage_schema;
            std::string storage_password_env;
        };

        [[nodiscard]] std::optional<SetupArgs> parse_setup_args(const std::vector<std::string>& args)
        {
            SetupArgs parsed;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                if (args[i] == "--yes" || args[i] == "-y")
                {
                    parsed.yes = true;
                }
                else if (args[i] == "--role" && i + 1 < args.size())
                {
                    parsed.role = args[++i];
                }
                else if (args[i] == "--port" && i + 1 < args.size())
                {
                    const std::string& text = args[++i];
                    int value = 0;
                    try
                    {
                        std::size_t used = 0;
                        value = std::stoi(text, &used);
                        if (used != text.size())
                        {
                            value = 0;
                        }
                    }
                    catch (const std::exception&)
                    {
                        value = 0;
                    }
                    if (value < 1 || value > 65535)
                    {
                        std::cerr << kSetupPrefix << "--port must be a number from 1 to 65535 (got \"" << text << "\")" << std::endl;
                        return std::nullopt;
                    }
                    parsed.port = value;
                }
                else if (args[i] == "--unit-path" && i + 1 < args.size())
                {
                    parsed.unit_path = args[++i];
                }
                else if (args[i] == "--unit-template" && i + 1 < args.size())
                {
                    parsed.unit_template = args[++i];
                }
                else if (args[i] == "--desktop-dir" && i + 1 < args.size())
                {
                    parsed.desktop_dir = args[++i];
                }
                else if (args[i] == "--project-root" && i + 1 < args.size())
                {
                    parsed.project_root = args[++i];
                }
                else if (args[i] == "--command" && i + 1 < args.size())
                {
                    parsed.command = args[++i];
                }
                else if (args[i] == "--url" && i + 1 < args.size())
                {
                    parsed.url = args[++i];
                }
                else if (args[i] == "--token" && i + 1 < args.size())
                {
                    parsed.token = args[++i];
                }
                else if (args[i] == "--token-env" && i + 1 < args.size())
                {
                    parsed.token_env = args[++i];
                }
                else if (args[i] == "--storage" && i + 1 < args.size())
                {
                    parsed.storage = args[++i];
                }
                else if (args[i] == "--dsn" && i + 1 < args.size())
                {
                    parsed.storage_dsn = args[++i];
                }
                else if (args[i] == "--schema" && i + 1 < args.size())
                {
                    parsed.storage_schema = args[++i];
                }
                else if (args[i] == "--password-env" && i + 1 < args.size())
                {
                    parsed.storage_password_env = args[++i];
                }
                else if (args[i] == "--workspace" && i + 1 < args.size())
                {
                    parsed.workspace = args[++i];
                }
                else if (args[i] == "--repo" && i + 1 < args.size())
                {
                    parsed.repo = args[++i];
                }
                else if (args[i] == "--mcp-json" && i + 1 < args.size())
                {
                    parsed.mcp_json_path = args[++i];
                }
                else if (args[i] == "--claude-md" && i + 1 < args.size())
                {
                    parsed.claude_md_path = args[++i];
                }
                else if (args[i] == "--claude-settings" && i + 1 < args.size())
                {
                    parsed.claude_settings_path = args[++i];
                }
                else if (args[i] == "--no-mcp-json")
                {
                    parsed.no_mcp_json = true;
                }
                else if (args[i] == "--no-claude-md")
                {
                    parsed.no_claude_md = true;
                }
                else if (args[i] == "--no-hooks")
                {
                    parsed.no_hooks = true;
                }
                else if (args[i] == "--force")
                {
                    parsed.force = true;
                }
                else if (args[i] == "--seed-profiles")
                {
                    parsed.seed_profiles = true;
                }
                else if (args[i] == "--seed-briefs")
                {
                    parsed.seed_briefs = true;
                }
                else if (args[i] == "--profiles-dir" && i + 1 < args.size())
                {
                    parsed.profiles_dir = args[++i];
                }
                else if (args[i] == "--briefs-dir" && i + 1 < args.size())
                {
                    parsed.briefs_dir = args[++i];
                }
                else if (args[i] == "--model-kind" && i + 1 < args.size())
                {
                    parsed.model_kind = args[++i];
                }
                else if (args[i] == "--model" && i + 1 < args.size())
                {
                    parsed.model = args[++i];
                }
                else if (args[i] == "--model-host-config" && i + 1 < args.size())
                {
                    parsed.model_host_config = args[++i];
                }
                else if (args[i] == "--context-tokens" && i + 1 < args.size())
                {
                    const std::string& text = args[++i];
                    int value = 0;
                    try
                    {
                        std::size_t used = 0;
                        value = std::stoi(text, &used);
                        if (used != text.size())
                        {
                            value = 0;
                        }
                    }
                    catch (const std::exception&)
                    {
                        value = 0;
                    }
                    if (value < 1 || value > (1 << 24))
                    {
                        std::cerr << kSetupPrefix << "--context-tokens must be a number from 1 to 16777216 (got \"" << text << "\")" << std::endl;
                        return std::nullopt;
                    }
                    parsed.context_tokens = value;
                }
                else
                {
                    std::cerr << kSetupPrefix << "unrecognized argument \"" << args[i] << "\"\n"
                              << "usage: " << Brand::kProductName << " setup [--yes] [--role ROLE[,ROLE...]] [--project-root PATH] [--command CMD]\n"
                                 "                    (roles: local, client, server, dashboard, model-host)\n"
                                 "                    [--port N] [--unit-path PATH] [--unit-template PATH] [--desktop-dir DIR]\n"
                                 "                    [--url URL] [--token TOKEN] [--token-env NAME] [--workspace WS] [--repo KEY]\n"
                                 "                    [--storage sqlite|postgres] [--dsn DSN] [--schema NAME] [--password-env NAME]\n"
                                 "                    [--mcp-json PATH] [--claude-md PATH] [--claude-settings PATH]\n"
                                 "                    [--no-mcp-json] [--no-claude-md] [--no-hooks] [--force]\n"
                                 "                    [--seed-profiles] [--seed-briefs] [--profiles-dir DIR] [--briefs-dir DIR]\n"
                                 "                    [--model-kind ollama|llama_server] [--model NAME|PATH] [--context-tokens N]\n"
                                 "                    [--model-host-config PATH]   (model-host role)"
                              << std::endl;
                    return std::nullopt;
                }
            }
            return parsed;
        }

        // stdin-driven prompt, used only when !assume_yes — every call site
        // that could reach this under --yes has already returned an error
        // naming the missing flag instead.
        [[nodiscard]] std::string prompt_line(const std::string& question, const std::string& default_value)
        {
            std::cout << question;
            if (!default_value.empty())
            {
                std::cout << " [" << default_value << "]";
            }
            std::cout << ": ";
            std::string line;
            if (!std::getline(std::cin, line) || line.empty())
            {
                return default_value;
            }
            return line;
        }

        [[nodiscard]] bool confirm(const std::string& question, bool assume_yes)
        {
            if (assume_yes)
            {
                std::cout << question << " -- auto-confirmed (--yes)\n";
                return true;
            }
            std::cout << question << " [y/N]: ";
            std::string line;
            std::getline(std::cin, line);
            return !line.empty() && (line[0] == 'y' || line[0] == 'Y');
        }

        [[nodiscard]] std::optional<SetupRoles> resolve_role(const SetupArgs& args)
        {
            if (!args.role.empty())
            {
                auto roles = parse_setup_roles(args.role);
                if (!roles)
                {
                    std::cerr << kSetupPrefix << roles.error() << std::endl;
                    return std::nullopt;
                }
                return *roles;
            }
            if (args.yes)
            {
                std::cerr << kSetupPrefix << "--role is required together with --yes (comma list of local|client|server|dashboard|model-host)"
                          << std::endl;
                return std::nullopt;
            }
            for (;;)
            {
                const std::string choice = prompt_line(
                    "What is this machine? Pick one or more, comma-separated: local (spawn kaarne directly via path) / client (connect to an "
                    "existing server) / server (run kaarne for a team/LAN) / dashboard (desktop window) / model-host (run a local model server)",
                    "local");
                auto roles = parse_setup_roles(choice);
                if (roles)
                {
                    return *roles;
                }
                std::cout << "  " << roles.error() << "\n";
            }
        }

        // The wizard's Storage step, after the role step.
        // SQLite is the default and writes nothing. Postgres asks for the DSN (refused when it
        // carries a password), the schema and the NAME of the env var that holds the password --
        // the value is never read, prompted for, echoed or stored. It persists through
        // Orchestrator::set_storage and probes through Orchestrator::run_storage_check, the same
        // two calls `kaarne --set-storage` and `kaarne storage check` make. A failed probe restores
        // SQLite. Returns nullopt to carry on, or the exit code to stop with.

        // The raw `storage.backend` text in config.json, when the file names one. Read only --
        // the write goes through set_storage.
        [[nodiscard]] std::optional<std::string> configured_storage_backend()
        {
            std::ifstream in(Orchestrator::roots_config_path(), std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("storage") || !parsed.at("storage").is_object())
            {
                return std::nullopt;
            }
            const auto& storage = parsed.at("storage");
            if (!storage.contains("backend") || !storage.at("backend").is_string())
            {
                return std::nullopt;
            }
            return storage.at("backend").get<std::string>();
        }

        // True when config.json already holds a usable `storage.pool.readers` (a JSON integer in
        // 0..kMaxStoragePoolReaders -- the same test resolve_storage_config applies). Read only.
        [[nodiscard]] bool configured_storage_pool_readers_present()
        {
            std::ifstream in(Orchestrator::roots_config_path(), std::ios::binary);
            if (!in)
            {
                return false;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            const auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains(Orchestrator::storage_config_key()) ||
                !parsed.at(Orchestrator::storage_config_key()).is_object())
            {
                return false;
            }
            const auto& storage = parsed.at(Orchestrator::storage_config_key());
            if (!storage.contains(Orchestrator::storage_pool_config_key()) || !storage.at(Orchestrator::storage_pool_config_key()).is_object())
            {
                return false;
            }
            const auto& pool = storage.at(Orchestrator::storage_pool_config_key());
            if (!pool.contains(Orchestrator::storage_pool_readers_config_key()) ||
                !pool.at(Orchestrator::storage_pool_readers_config_key()).is_number_integer())
            {
                return false;
            }
            const auto readers = pool.at(Orchestrator::storage_pool_readers_config_key()).get<long long>();
            return readers >= 0 && readers <= Orchestrator::kMaxStoragePoolReaders;
        }

        void print_stored_storage(const Orchestrator::StoredStorageConfig& stored)
        {
            std::cout << "storage: " << Orchestrator::storage_backend_label(stored.backend) << " written to config.json\n"
                      << "  dsn:          " << (stored.dsn ? Orchestrator::redact_storage_dsn(*stored.dsn) : std::string("(unset)")) << "\n"
                      << "  schema:       " << stored.schema << "\n"
                      << "  password_env: " << stored.password_env << " (the NAME of the variable; its value is never read or stored)\n"
                      << "  pool.readers: " << stored.pool_readers << "\n";
        }

        // The storage env overrides (KAARNE_STORAGE_BACKEND / _DSN / _SCHEMA) set non-empty in this
        // process -- NAMES only, never a value. Same test as Orchestrator::resolve_storage (env wins when
        // non-empty), so whatever is listed here really shadows config.json.
        [[nodiscard]] std::vector<std::string> storage_env_overrides()
        {
            std::vector<std::string> names;
            for (const std::string& name : {Orchestrator::storage_backend_env_var_name(), Orchestrator::storage_dsn_env_var_name(),
                                            Orchestrator::storage_schema_env_var_name()})
            {
                if (const auto value = getenv_string(name.c_str()); value && !value->empty())
                {
                    names.push_back(brand_env_set_name(name));
                }
            }
            return names;
        }

        [[nodiscard]] std::optional<int> storage_step(const SetupArgs& setup)
        {
            const bool postgres_only_flags =
                !setup.storage_dsn.empty() || !setup.storage_schema.empty() || !setup.storage_password_env.empty();

            if (setup.storage.empty() && setup.yes)
            {
                if (postgres_only_flags)
                {
                    std::cerr << kSetupPrefix << "--dsn, --schema and --password-env need --storage postgres" << std::endl;
                    return 1;
                }
                return std::nullopt; // --yes without --storage: SQLite, nothing written, nothing claimed
            }

            // An environment override shadows config.json: whatever this step wrote, Kaarne (and
            // run_storage_check) would resolve the environment's backend/dsn/schema instead -- a check
            // that "passes" on the env's SQLite, or a "kept SQLite" while the env still says postgres.
            // Refuse before the menu and before any write, naming the variables (never their values).
            if (const auto shadow = storage_env_overrides(); !shadow.empty())
            {
                std::string names;
                for (const auto& name : shadow)
                {
                    names += (names.empty() ? "" : ", ") + name;
                }
                std::cerr << kSetupPrefix << "storage: " << names << (shadow.size() == 1 ? " is" : " are")
                          << " set in this environment and override" << (shadow.size() == 1 ? "s" : "")
                          << " config.json's storage settings; unset " << (shadow.size() == 1 ? "it" : "them")
                          << " to choose storage here. Nothing written." << std::endl;
                return setup.yes ? std::optional<int>(1) : std::nullopt; // interactive: carry on, storage untouched
            }

            std::string backend_text = setup.storage;
            if (backend_text.empty())
            {
                std::cout << "Where should Kaarne keep its database?\n"
                          << "  [1] SQLite   - the project's .kaarne/kaarne.db, zero config\n"
                          << "  [2] Postgres - a shared database server (asked next: DSN, schema, password variable name)\n";
                for (;;)
                {
                    std::string choice = prompt_line("Pick 1 or 2", "1");
                    std::transform(choice.begin(), choice.end(), choice.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (choice == "1" || choice == "sqlite")
                    {
                        backend_text = "sqlite";
                        break;
                    }
                    if (choice == "2" || choice == "postgres")
                    {
                        backend_text = "postgres";
                        break;
                    }
                    std::cout << "  enter 1 (SQLite) or 2 (Postgres)\n";
                }
            }

            const auto backend = Orchestrator::parse_storage_backend(backend_text);
            if (!backend)
            {
                std::cerr << kSetupPrefix << "--storage must be sqlite or postgres (got \"" << backend_text << "\")" << std::endl;
                return 1;
            }

            if (*backend == Orchestrator::StorageBackend::Sqlite)
            {
                if (postgres_only_flags)
                {
                    std::cerr << kSetupPrefix << "--dsn, --schema and --password-env apply to --storage postgres only" << std::endl;
                    return 1;
                }
                const auto configured = configured_storage_backend();
                const auto configured_backend = configured ? Orchestrator::parse_storage_backend(*configured) : std::nullopt;
                if (!configured || (configured_backend && *configured_backend == Orchestrator::StorageBackend::Sqlite))
                {
                    std::cout << "storage: SQLite (the project's .kaarne/kaarne.db) -- nothing written\n";
                    return std::nullopt;
                }
                if (!confirm("config.json names storage backend \"" + *configured + "\"; switch it to SQLite?", setup.yes))
                {
                    std::cout << "storage: config.json still names \"" << *configured << "\" -- left unchanged\n";
                    return std::nullopt;
                }
                const auto stored = Orchestrator::set_storage("sqlite", std::nullopt, std::nullopt, std::nullopt, std::nullopt);
                if (!stored)
                {
                    std::cerr << kSetupPrefix << "storage: " << stored.error().message << std::endl;
                    return 1;
                }
                std::cout << "storage: SQLite (written to config.json)\n";
                return std::nullopt;
            }

            // Postgres. Every refusal below happens before the first write.
            std::string dsn = setup.storage_dsn;
            if (dsn.empty())
            {
                if (setup.yes)
                {
                    std::cerr << kSetupPrefix << "--dsn is required together with --yes for --storage postgres" << std::endl;
                    return 1;
                }
                dsn = prompt_line("Postgres DSN (libpq keyword/value or URI; no password in it, e.g. host=db.lan dbname=kaarne user=kaarne)", "");
                if (dsn.empty())
                {
                    std::cerr << kSetupPrefix << "a Postgres DSN is required for --storage postgres; nothing written" << std::endl;
                    return 1;
                }
            }
            if (Orchestrator::storage_dsn_carries_password(dsn))
            {
                // The DSN itself is not echoed: it is the thing that carries the secret.
                std::cerr << kSetupPrefix << "the DSN carries a password; put the password in an environment variable and pass its NAME with "
                             "--password-env instead. Nothing written."
                          << std::endl;
                return 1;
            }

            std::string schema = setup.storage_schema;
            if (schema.empty())
            {
                schema = setup.yes ? Orchestrator::default_storage_schema()
                                   : prompt_line("Schema for this project root", Orchestrator::default_storage_schema());
            }

            std::string password_env = setup.storage_password_env;
            if (password_env.empty())
            {
                password_env = setup.yes ? Orchestrator::storage_password_env_var_name()
                                         : prompt_line("Name of the environment variable that holds the database password (the value is never asked for or stored)",
                                                       Orchestrator::storage_password_env_var_name());
            }
            if (!Orchestrator::is_valid_env_var_name(password_env))
            {
                // Not echoed: a mistyped value could be the password itself.
                std::cerr << kSetupPrefix << "the password variable must be the NAME of an environment variable ([A-Za-z_][A-Za-z0-9_]*), "
                             "not its value; nothing written"
                          << std::endl;
                return 1;
            }

            // pool.readers: an operator's existing tuning survives (nullopt = set_storage leaves the key
            // untouched); the default is written only when config.json holds no usable value.
            const std::optional<std::string> pool_readers =
                configured_storage_pool_readers_present() ? std::nullopt
                                                           : std::optional<std::string>(std::to_string(Orchestrator::kDefaultStoragePoolReaders));
            const auto stored = Orchestrator::set_storage("postgres", dsn, schema, password_env, pool_readers);
            if (!stored)
            {
                std::cerr << kSetupPrefix << "storage: " << stored.error().message << std::endl;
                return 1;
            }
            print_stored_storage(*stored);

            const Orchestrator::StorageCheck check = Orchestrator::run_storage_check();
            std::cout << Orchestrator::storage_check_to_json(check) << "\n";
            if (check.reachable && check.writable && !check.error)
            {
                std::cout << "storage: postgres check passed\n";
                return std::nullopt;
            }

            const std::string reason = check.error ? *check.error : std::string("the database is not reachable and writable");
            const auto restored = Orchestrator::set_storage("sqlite", std::nullopt, std::nullopt, std::nullopt, std::nullopt);
            if (restored)
            {
                std::cout << "storage check failed: " << reason << " — kept SQLite\n";
            }
            else
            {
                std::cout << "storage check failed: " << reason << " — could not restore SQLite: " << restored.error().message << "\n";
            }
            // Interactive: the wizard carries on on SQLite. --yes: unresolvable is a named error, never a guess.
            return setup.yes ? std::optional<int>(1) : std::nullopt;
        }

        void print_detected_state(const SetupDetectedState& state)
        {
            std::cout << kSetupPrefix << "detected state —\n"
                       << "  " << Brand::kProductName << " on PATH:           " << (state.binary_on_path ? "yes" : "no") << "\n"
                       << "  .mcp.json:                " << (state.mcp_json_exists ? "present" : "absent") << "\n"
                       << "  CLAUDE.md:                 "
                       << (!state.claude_md_exists ? "absent"
                                                    : (state.claude_md_block_present
                                                              ? (std::string("present, <kaarne> block present") +
                                                                    (state.claude_md_block_version
                                                                            ? (" (version " + std::to_string(*state.claude_md_block_version) + ")")
                                                                            : std::string(" (no version marker)")) +
                                                                    (state.claude_md_section_count > 1
                                                                            ? (", " + std::to_string(state.claude_md_section_count) + " sections")
                                                                            : std::string()))
                                                              : "present, <kaarne> block absent"))
                       << "\n"
                       << "  AGENTS.md:                 " << (state.agents_md_exists ? "present (never modified by setup)" : "absent") << "\n"
                       << "  .claude/settings.json:     "
                       << (!state.claude_settings_exists ? "absent"
                                                          : (state.claude_settings_has_kaarne_hooks ? "present, kaarne hooks present"
                                                                                                    : "present, kaarne hooks absent"))
                       << "\n"
                       << "  git repository:            " << (state.is_git_repo ? "yes" : "no") << "\n"
#ifdef _WIN32
                       << "  WSL available:             " << (state.wsl_available ? "yes" : "no") << "\n"
#endif
                       << std::endl;
        }

        // Shared dry-run-diff-then-consent-then-write shape for both the
        // .mcp.json and hooks steps below: `writer` is called once against
        // a throwaway copy of the current file (seeded with its real
        // bytes, or empty if it doesn't exist yet) to compute what WOULD
        // change, without touching the real path; if that preview differs
        // from the current bytes, it's printed and consent is asked for;
        // only on consent is `writer` called a second time, for real,
        // against `real_path` itself.
        using Writer = std::function<std::expected<void, std::string>(const std::string& path)>;

        [[nodiscard]] std::string line_diff(const std::string& before, const std::string& after);

        [[nodiscard]] std::expected<void, std::string> apply_with_consent(
            const std::string& real_path, const std::string& label, bool assume_yes, const Writer& writer, bool show_diff = false)
        {
            bool existed = false;
            const std::string before = read_file_or_empty(real_path, existed);

            // The preview copy lives beside `real_path`, so its parent
            // directory needs to exist too even on a from-scratch install
            // where e.g. .claude/ itself hasn't been created yet.
            std::error_code preview_dir_ec;
            std::filesystem::create_directories(std::filesystem::path(real_path).parent_path(), preview_dir_ec);

            // The preview file spells the product name; only setup ever
            // reads or writes it.
            const std::string preview_path = real_path + "." + std::string(Brand::kProductName) + "-setup-preview.tmp";
            // Seed the preview only when the real file exists. A missing real
            // file must stay missing in the preview too: the writers treat
            // "absent" as an empty document, but an existing zero-byte file as
            // invalid JSON ("exists but is not valid JSON"), so seeding an
            // empty preview made every from-scratch .mcp.json write fail.
            if (existed)
            {
                std::ofstream out(preview_path, std::ios::binary | std::ios::trunc);
                out << before;
            }
            else
            {
                // ...and a preview left behind by a crashed earlier run must not
                // be merged into either: clear it so the writer starts from absent.
                std::error_code stale_ec;
                std::filesystem::remove(preview_path, stale_ec);
            }
            if (auto written = writer(preview_path); !written)
            {
                std::error_code remove_ec;
                std::filesystem::remove(preview_path, remove_ec);
                return std::unexpected(written.error());
            }
            bool preview_existed = false;
            const std::string after = read_file_or_empty(preview_path, preview_existed);
            std::error_code remove_ec;
            std::filesystem::remove(preview_path, remove_ec);

            if (before == after)
            {
                std::cout << kSetupPrefix << label << " — already up to date, nothing to change.\n";
                return {};
            }

            std::cout << "\n----- " << label << " (" << real_path << ") " << (existed ? "will be updated" : "will be created") << " -----\n";
            if (show_diff && existed)
            {
                std::cout << "(diff: - removed, + added)\n" << line_diff(before, after);
            }
            else
            {
                std::cout << after;
            }
            std::cout << "-----------------------------------------------------------------\n";
            if (!confirm("Write this to " + real_path + "?", assume_yes))
            {
                std::cout << kSetupPrefix << "skipped " << label << " (declined).\n";
                return {};
            }

            std::error_code dir_ec;
            std::filesystem::create_directories(std::filesystem::path(real_path).parent_path(), dir_ec);
            if (auto written = writer(real_path); !written)
            {
                return std::unexpected(written.error());
            }
            std::cout << kSetupPrefix << "wrote " << real_path << "\n";
            return {};
        }

    } // namespace

    void install_scope_from_database(Storage::Database& db, const std::filesystem::path& target, InstallContext& ctx)
    {
        auto repo_id = Storage::find_repo_id_for_path(db, utf8_string(target));
        if (!repo_id || !*repo_id)
        {
            return;
        }
        auto summary = Storage::find_repo_summary(db, **repo_id);
        if (!summary || !*summary)
        {
            return;
        }
        // A repo bound to a workspace is named by that
        // workspace's slug now and its repo_key (repo.workspace_id), never by the slug frozen in the
        // root_path string; only a repo with no workspace falls back to parsing root_path, as before.
        std::optional<std::int64_t> workspace_id;
        if (auto bound = Storage::repo_workspace_id(db, **repo_id); bound && *bound)
        {
            workspace_id = **bound;
        }
        std::optional<std::pair<std::string, std::string>> canonical;
        if (workspace_id)
        {
            if (auto live = Storage::live_repo_name(db, **repo_id); live && *live)
            {
                if (const auto slash = (*live)->find('/'); slash != std::string::npos)
                {
                    canonical = std::pair<std::string, std::string>{(*live)->substr(0, slash), (*live)->substr(slash + 1)};
                }
            }
        }
        else
        {
            canonical = Storage::parse_canonical_repo((*summary)->root_path);
            if (canonical)
            {
                if (auto found = Storage::find_workspace_id(db, canonical->first); found && *found)
                {
                    workspace_id = **found;
                }
            }
        }
        if (!canonical)
        {
            return; // a repo never assigned to a workspace has no owner to name
        }
        ctx.workspace = canonical->first;
        ctx.repo = canonical->second;
        if (auto local_root = Storage::repo_local_root(db, **repo_id); local_root && local_root->has_value())
        {
            ctx.repo_root = **local_root;
        }
        if (workspace_id)
        {
            if (auto workspace = Storage::find_workspace_summary(db, *workspace_id); workspace && workspace->has_value())
            {
                ctx.workspace_name = (*workspace)->label.empty() ? (*workspace)->slug : (*workspace)->label;
            }
        }
    }

    namespace
    {
        // The CLAUDE.md step is kept separate from apply_with_consent
        // above (rather than forced through the same generic shape):
        // apply_claudemd_section is pure and already gives back exactly
        // the action taken plus the byte-preservation guarantee, so
        // showing the block alone (not the whole, possibly large,
        // resulting file) is both cheaper and a more honest "here is what
        // changes" than diffing two full files would be.
        // The install-scope values the <kaarne> section's `{{name}}` macros take, for the
        // checkout at `target`. An explicit workspace (--workspace) is taken as given and the database is not
        // opened at all; otherwise the registered repo owning `target` (a linked worktree resolves to its
        // primary) supplies workspace, repo and repo_root through a READ-ONLY open of the project database.
        // Whatever cannot be determined stays unset -- render_claudemd_section then refuses naming the macro;
        // nothing is guessed.
        [[nodiscard]] InstallContext build_install_context(
            const std::filesystem::path& target, const std::string& workspace_arg, const std::string& repo_arg)
        {
            InstallContext ctx;
            ctx.kaarne_home = utf8_string(Orchestrator::kaarne_home_dir());
            ctx.install_dir = utf8_string(Platform::self_exe().parent_path());
            ctx.os = std::string(Platform::platform_name());
            if (!workspace_arg.empty())
            {
                ctx.workspace = workspace_arg;
                if (!repo_arg.empty())
                {
                    ctx.repo = repo_arg;
                }
                return ctx;
            }

            std::filesystem::path database = path_from_utf8(resolve_database_path(
                brand_env("REPO_ROOT"), brand_env("PROJECT_ROOT"), getenv_string("CLAUDE_PROJECT_DIR"), kDefaultDatabasePath));
            if (database.is_relative())
            {
                database = target / database;
            }
            std::error_code ec;
            if (!std::filesystem::exists(database, ec) || ec)
            {
                return ctx;
            }
            auto db = Storage::Database::open_read_only(utf8_string(database.lexically_normal()));
            if (!db)
            {
                return ctx;
            }
            install_scope_from_database(*db, target, ctx);
            return ctx;
        }

        [[nodiscard]] std::expected<void, std::string> apply_claude_md_with_consent(
            const std::string& claude_md_path, bool assume_yes, const std::filesystem::path& project_root, const std::string& workspace,
            const std::string& repo)
        {
            bool exists = false;
            const std::string existing = read_file_or_empty(claude_md_path, exists);
            auto rendered = render_claudemd_section(build_install_context(project_root, workspace, repo));
            if (!rendered)
            {
                // Not a failure of the install: the section's `{{workspace}}` has no value to take (no --workspace
                // and no registered repo owns this directory), and a guessed slug would send agents' journal
                // entries to the wrong workspace. Say what to do; `kaarne doctor` reports the missing section.
                std::cout << kSetupPrefix << "CLAUDE.md <kaarne> section — skipped. " << rendered.error() << "\n"
                          << "  Pass --workspace WS (the workspace slug), or register this repo first and re-run `" << Brand::kProductName << " setup`;\n"
                          << "  `" + Brand::brand_command("claudemd --raw` prints the unexpanded template.\n");
                return {};
            }
            const std::string section = std::move(*rendered);
            auto applied = apply_claudemd_section(existing, exists, section);
            if (!applied)
            {
                return std::unexpected(applied.error());
            }
            // A further section setup does not remove is named, never deleted -- by its lines
            // in the file as written (a prepend or a longer section moves them).
            const auto found = detect_claudemd_section(existing, exists);
            const auto written = detect_claudemd_section(applied->new_content, true);
            const auto say_kept_extra = [&written, &claude_md_path] {
                if (written.extra_sections > 0)
                {
                    std::cout << kSetupPrefix << "kept: " << claude_md_path << " lines " << written.extra_first_line << "-"
                              << written.extra_last_line << " hold another Kaarne section" << (written.extra_sections > 1 ? " (and more)" : "")
                              << "; setup never removes it (it may be your own text) -- delete it by hand if it is a stale copy.\n";
                }
            };
            if (applied->new_content == existing)
            {
                std::cout << kSetupPrefix << "CLAUDE.md <kaarne> section — already up to date.\n";
                say_kept_extra();
                return {};
            }

            const char* action_word = applied->action == ClaudeMdSectionAction::Created ? "create"
                : applied->action == ClaudeMdSectionAction::Prepended                    ? "prepend the <kaarne> block to"
                                                                                           : "replace the <kaarne> block in place within";
            std::cout << "\n" << kSetupPrefix << "would " << action_word << " " << claude_md_path << " (" << existing.size()
                       << " existing byte(s), all preserved outside the block).\n"
                       << "----- <kaarne> section to write -----\n"
                       << section << "-------------------------------------\n";
            if (!confirm("Write this to " + claude_md_path + "?", assume_yes))
            {
                std::cout << kSetupPrefix << "skipped CLAUDE.md (declined).\n";
                return {};
            }

            std::error_code dir_ec;
            std::filesystem::create_directories(std::filesystem::path(claude_md_path).parent_path(), dir_ec);
            std::ofstream out(claude_md_path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return std::unexpected("could not write " + claude_md_path);
            }
            out << applied->new_content;
            std::cout << kSetupPrefix << "wrote " << claude_md_path << "\n";
            say_kept_extra();
            return {};
        }

        // ---- The seed step (shipped profiles + briefs) ---------------------------------

        struct CapturedCall
        {
            int rc = 0;
            std::string out;
            std::string err;
        };

        // Runs `fn` with std::cout / std::cerr redirected into strings, so the AdminCli import's own
        // dry-run diff can be shown (and inspected) here instead of being re-implemented.
        [[nodiscard]] CapturedCall capture_streams(const std::function<int()>& fn)
        {
            std::ostringstream out;
            std::ostringstream err;
            auto* old_out = std::cout.rdbuf(out.rdbuf());
            auto* old_err = std::cerr.rdbuf(err.rdbuf());
            CapturedCall call;
            try
            {
                call.rc = fn();
            }
            catch (...)
            {
                std::cout.rdbuf(old_out);
                std::cerr.rdbuf(old_err);
                throw;
            }
            std::cout.rdbuf(old_out);
            std::cerr.rdbuf(old_err);
            call.out = out.str();
            call.err = err.str();
            return call;
        }

        // `explicit_dir` when given; otherwise the installed package's folder beside the binary
        // (profiles/ or briefs/ — the package layout), then the source tree's packaging/<name>.
        // Empty when none exists.
        [[nodiscard]] std::filesystem::path locate_shipped_dir(const std::string& explicit_dir, const char* name)
        {
            if (!explicit_dir.empty())
            {
                return path_from_utf8(explicit_dir);
            }
            const auto exe_dir = Platform::self_exe().parent_path();
            for (const auto& candidate : {exe_dir / name, exe_dir / "packaging" / name})
            {
                std::error_code ec;
                if (std::filesystem::is_directory(candidate, ec) && !ec)
                {
                    return candidate;
                }
            }
            return {};
        }

        [[nodiscard]] bool has_line_starting_with(const std::string& text, const std::string& prefix)
        {
            std::istringstream lines(text);
            std::string line;
            while (std::getline(lines, line))
            {
                if (line.starts_with(prefix))
                {
                    return true;
                }
            }
            return false;
        }

        void print_indented(const std::string& text)
        {
            std::istringstream lines(text);
            std::string line;
            while (std::getline(lines, line))
            {
                std::cout << "    " << line << "\n";
            }
        }

        // Seeds the shipped profiles into `workspace` through the profile import (skip-existing: a profile that
        // already exists is never touched). Dry-run diff first; the real import runs only on consent.
        // Declined, nothing to add, or any failure before the real run: the database is not written.
        // Returns false only when the step failed.
        [[nodiscard]] bool seed_profiles_step(const std::string& workspace, const std::filesystem::path& profiles_dir, bool assume_yes)
        {
            const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
            std::error_code ec;
            if (!std::filesystem::exists(path_from_utf8(database_path), ec) || ec)
            {
                std::cerr << kSetupPrefix << "no Kaarne database at " << database_path << " yet, so there is no workspace \"" << workspace
                          << "\" to seed. Index a repo into it first (kaarne-index --workspace " << workspace
                          << " ...), then re-run `" << Brand::kProductName << " setup --seed-profiles --workspace " << workspace << "`." << std::endl;
                return false;
            }
            const std::string dir_text = utf8_string(profiles_dir);
            const auto preview = capture_streams([&]() { return run_import_profiles({workspace, dir_text, "--skip-existing", "--dry-run"}); });
            if (preview.rc != 0)
            {
                std::cerr << kSetupPrefix << "could not prepare the profile import for workspace \"" << workspace << "\":\n" << preview.err << std::flush;
                return false;
            }
            if (!has_line_starting_with(preview.out, "would "))
            {
                std::cout << kSetupPrefix << "default profiles — workspace \"" << workspace << "\" already has them, nothing to change.\n";
                return true;
            }
            std::cout << "\n----- seed default profiles into workspace \"" << workspace << "\" (database " << database_path << ") -----\n";
            print_indented(preview.out);
            if (!preview.err.empty())
            {
                print_indented(preview.err);
            }
            std::cout << "(existing profiles are left untouched; nothing is written until you confirm)\n"
                      << "-----------------------------------------------------------------\n";
            if (!confirm("Seed these profiles into workspace \"" + workspace + "\"?", assume_yes))
            {
                std::cout << kSetupPrefix << "skipped the default profiles (declined).\n";
                return true;
            }
            const auto applied = capture_streams([&]() { return run_import_profiles({workspace, dir_text, "--skip-existing"}); });
            if (applied.rc != 0)
            {
                std::cerr << kSetupPrefix << "the profile import failed (nothing was imported):\n" << applied.err << std::flush;
                return false;
            }
            print_indented(applied.out);
            std::cout << kSetupPrefix << "seeded the default profiles into workspace \"" << workspace << "\".\n";
            return true;
        }

        // Copies the shipped briefs/*.md into <project_root>/.kaarne/briefs/. A file that already exists
        // there is never overwritten (listed as "keep"). Dry-run listing first; files are written only
        // on consent. Returns false only when the step failed.
        [[nodiscard]] bool seed_briefs_step(const std::filesystem::path& briefs_dir, const std::filesystem::path& project_root, bool assume_yes)
        {
            std::vector<std::filesystem::path> sources;
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(briefs_dir, ec))
            {
                if (entry.is_regular_file() && entry.path().extension() == ".md")
                {
                    sources.push_back(entry.path());
                }
            }
            if (ec || sources.empty())
            {
                std::cerr << kSetupPrefix << "no brief files (*.md) found in " << utf8_string(briefs_dir) << std::endl;
                return false;
            }
            std::sort(sources.begin(), sources.end());
            const std::filesystem::path target_dir = project_root / Brand::kHomeDirName / "briefs";
            std::vector<std::filesystem::path> to_create;
            std::ostringstream plan;
            for (const auto& source : sources)
            {
                const auto target = target_dir / source.filename();
                std::error_code exists_ec;
                if (std::filesystem::exists(target, exists_ec))
                {
                    plan << "    keep    " << source.filename().string() << " (already exists; never overwritten)\n";
                }
                else
                {
                    plan << "    create  " << source.filename().string() << "\n";
                    to_create.push_back(source);
                }
            }
            if (to_create.empty())
            {
                std::cout << kSetupPrefix << "briefs — " << utf8_string(target_dir) << " already has every shipped brief, nothing to change.\n";
                return true;
            }
            std::cout << "\n----- copy default briefs into " << utf8_string(target_dir) << " -----\n" << plan.str()
                      << "-----------------------------------------------------------------\n";
            if (!confirm("Copy these briefs into " + utf8_string(target_dir) + "?", assume_yes))
            {
                std::cout << kSetupPrefix << "skipped the default briefs (declined).\n";
                return true;
            }
            std::filesystem::create_directories(target_dir, ec);
            for (const auto& source : to_create)
            {
                std::error_code copy_ec;
                std::filesystem::copy_file(source, target_dir / source.filename(), std::filesystem::copy_options::skip_existing, copy_ec);
                if (copy_ec)
                {
                    std::cerr << kSetupPrefix << "could not copy " << source.filename().string() << ": " << copy_ec.message() << std::endl;
                    return false;
                }
            }
            std::cout << kSetupPrefix << "copied " << to_create.size() << " brief(s) into " << utf8_string(target_dir) << "\n";
            return true;
        }

        // ---- The model-host role -------------------------------------------------------

        // A plain line diff (LCS) of two texts: "  " unchanged, "- " removed, "+ " added. Files here are a
        // handful of lines, so the quadratic table is fine.
        [[nodiscard]] std::string line_diff(const std::string& before, const std::string& after)
        {
            const auto split = [](const std::string& text) {
                std::vector<std::string> lines;
                std::istringstream in(text);
                std::string line;
                while (std::getline(in, line))
                {
                    lines.push_back(line);
                }
                return lines;
            };
            const auto a = split(before);
            const auto b = split(after);
            std::vector<std::vector<std::size_t>> lcs(a.size() + 1, std::vector<std::size_t>(b.size() + 1, 0));
            for (std::size_t i = a.size(); i-- > 0;)
            {
                for (std::size_t j = b.size(); j-- > 0;)
                {
                    lcs[i][j] = a[i] == b[j] ? lcs[i + 1][j + 1] + 1 : std::max(lcs[i + 1][j], lcs[i][j + 1]);
                }
            }
            std::ostringstream out;
            std::size_t i = 0;
            std::size_t j = 0;
            while (i < a.size() || j < b.size())
            {
                if (i < a.size() && j < b.size() && a[i] == b[j])
                {
                    out << "  " << a[i] << "\n";
                    ++i;
                    ++j;
                }
                else if (j < b.size() && (i == a.size() || lcs[i][j + 1] >= lcs[i + 1][j]))
                {
                    out << "+ " << b[j++] << "\n";
                }
                else
                {
                    out << "- " << a[i++] << "\n";
                }
            }
            return out.str();
        }

        struct ModelHostStarter
        {
            std::string kind; // "ollama" | "llama_server"
            std::string model;
            int context_tokens = 8192;
            std::set<int> busy_ports; // ports a running server already answers on
        };

        [[nodiscard]] std::string lower_ascii(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        // The model-host.json that results from adding the starter server to `existing` (the file's current
        // bytes; `existed` false = no file yet). Existing servers are kept untouched and in order; the starter
        // is skipped (text returned unchanged) when a server of that name is already there. An existing file
        // the model host itself would refuse is an error: setup never repairs or overwrites it. The result is
        // checked with the model host's own parser, so a file written here is one `kaarne model-host run` loads.
        [[nodiscard]] std::expected<std::string, std::string> merge_model_host_starter(
            const std::string& existing, bool existed, const ModelHostStarter& starter)
        {
            using ordered = nlohmann::ordered_json;
            std::set<int> used = starter.busy_ports;
            ordered doc = ordered::object();
            doc["servers"] = ordered::array();
            const std::string name = starter.kind == "ollama" ? "ollama" : "llama-server";
            if (existed)
            {
                const auto current = ModelHost::parse_host_config(existing);
                if (!current)
                {
                    return std::unexpected("the existing file is not one the model host accepts (" + current.error() +
                                           ") -- fix or remove it first; setup will not touch it");
                }
                for (const auto& server : current->servers)
                {
                    if (lower_ascii(server.name) == lower_ascii(name))
                    {
                        return existing; // already there: nothing to add
                    }
                    used.insert(server.desired.port);
                }
                doc = ordered::parse(existing);
            }
            int port = starter.kind == "ollama" ? 11434 : 8080;
            while (used.contains(port))
            {
                ++port;
            }
            ordered entry = ordered::object();
            entry["name"] = name;
            entry["kind"] = starter.kind;
            if (!starter.model.empty())
            {
                entry["model"] = starter.model;
            }
            entry["contextTokens"] = starter.context_tokens;
            entry["parallel"] = 1;
            entry["bind"] = "127.0.0.1"; // loopback only
            entry["port"] = port;
            doc["servers"].push_back(std::move(entry));
            std::string text = doc.dump(2) + "\n";
            if (const auto check = ModelHost::parse_host_config(text); !check)
            {
                return std::unexpected("the starter does not load with the model host's own parser: " + check.error());
            }
            return text;
        }

        // "http://127.0.0.1:11434" -> 11434; 0 when there is no port.
        [[nodiscard]] int port_of_url(const std::string& url)
        {
            const auto colon = url.rfind(':');
            if (colon == std::string::npos || colon + 1 >= url.size())
            {
                return 0;
            }
            try
            {
                std::size_t used = 0;
                const int value = std::stoi(url.substr(colon + 1), &used);
                return value > 0 && value <= 65535 ? value : 0;
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }

        [[nodiscard]] bool write_text_atomically(const std::filesystem::path& path, const std::string& text)
        {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            const std::filesystem::path temp = path.string() + ".tmp";
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                out << text;
                out.flush();
                if (!out)
                {
                    return false;
                }
            }
            std::filesystem::rename(temp, path, ec);
            if (ec)
            {
                std::filesystem::remove(temp, ec);
                return false;
            }
            return true;
        }

        [[nodiscard]] std::optional<std::string> parse_model_kind(const std::string& text)
        {
            const std::string wanted = lower_ascii(text);
            if (wanted == "ollama")
            {
                return "ollama";
            }
            if (wanted == "llama_server" || wanted == "llama-server")
            {
                return "llama_server";
            }
            return std::nullopt;
        }

        // The model-host role: detect, show the report, then write (or extend) model-host.json behind a
        // dry-run diff and consent. Returns the exit code to stop with, or nullopt to carry on.
        // `config_ready` is set when the file ends up holding the starter (written now or already there).
        [[nodiscard]] std::optional<int> model_host_step(
            const SetupArgs& setup, const std::filesystem::path& config_path, const std::optional<ModelHost::DetectOptions>& detect_seam,
            bool& config_ready)
        {
            const auto fail = [](const std::string& message) -> std::optional<int> {
                std::cerr << kSetupPrefix << "model-host: " << message << std::endl;
                return 1;
            };

            const ModelHost::DetectOptions options = detect_seam ? *detect_seam : ModelHost::environment_options();
            const ModelHost::DetectReport report = ModelHost::detect(options);
            std::cout << kSetupPrefix << "model-host - what this machine has:\n" << ModelHost::to_text(report) << "\n";

            // Which kind of server the starter is for. Never a guess: one candidate resolves itself, none or
            // two is asked (or, under --yes, a named error).
            std::string kind;
            if (!setup.model_kind.empty())
            {
                const auto parsed_kind = parse_model_kind(setup.model_kind);
                if (!parsed_kind)
                {
                    return fail("--model-kind must be ollama or llama_server (got \"" + setup.model_kind + "\")");
                }
                kind = *parsed_kind;
            }
            else
            {
                const bool has_ollama = report.ollama.binary.found || report.ollama.server.running;
                const bool has_llama = report.llama_server.binary.found || report.llama_server.server.running;
                if (has_ollama != has_llama)
                {
                    kind = has_ollama ? "ollama" : "llama_server";
                }
                else if (setup.yes)
                {
                    return fail(std::string(has_ollama ? "both Ollama and llama-server were found" : "no model server (Ollama or llama-server) was found") +
                                ", so setup cannot tell which one the starter is for -- pass --model-kind ollama|llama_server (it will not guess)");
                }
                else
                {
                    const std::string answer = prompt_line("Which model server is the starter for? (ollama / llama_server)", "ollama");
                    const auto parsed_kind = parse_model_kind(answer);
                    if (!parsed_kind)
                    {
                        return fail("expected ollama or llama_server (got \"" + answer + "\")");
                    }
                    kind = *parsed_kind;
                }
            }

            ModelHostStarter starter;
            starter.kind = kind;
            starter.model = setup.model;
            starter.context_tokens = setup.context_tokens;
            if (kind == "llama_server" && starter.model.empty())
            {
                if (setup.yes)
                {
                    return fail("a llama-server entry needs a model -- pass --model PATH (a .gguf file); setup will not guess one");
                }
                starter.model = prompt_line("Path to the .gguf model file for llama-server", "");
                if (starter.model.empty())
                {
                    return fail("a llama-server entry needs a model (a .gguf file)");
                }
            }
            if (report.ollama.server.running && port_of_url(report.ollama.server.url) != 0)
            {
                starter.busy_ports.insert(port_of_url(report.ollama.server.url));
            }
            if (report.llama_server.server.running && port_of_url(report.llama_server.server.url) != 0)
            {
                starter.busy_ports.insert(port_of_url(report.llama_server.server.url));
            }

            const std::string config_text = utf8_string(config_path);
            // The writer reads the real file and puts the result at `path` (the preview copy first, then the real file).
            Writer writer = [&](const std::string& path) -> std::expected<void, std::string> {
                bool existed = false;
                const std::string current = read_file_or_empty(config_path, existed);
                auto merged = merge_model_host_starter(current, existed, starter);
                if (!merged)
                {
                    return std::unexpected(config_text + ": " + merged.error());
                }
                if (existed && *merged == current)
                {
                    return {}; // already has the starter: leave the file alone
                }
                if (!write_text_atomically(path, *merged))
                {
                    return std::unexpected("could not write " + path);
                }
                return {};
            };
            if (auto applied = apply_with_consent(config_text, "model-host.json", setup.yes, writer, /*show_diff=*/true); !applied)
            {
                return fail(applied.error());
            }
            std::error_code ec;
            config_ready = std::filesystem::exists(config_path, ec) && !ec;
            return std::nullopt;
        }
    } // namespace

    // `kaarne claudemd` — the isolation half: this used to run
    // inline in main.cpp (`std::cout << kaarne::claudemd_section_text();`),
    // the one place that file included a Claude-specific header directly.
    // Grouped here rather than a new file: main.cpp's own comment already
    // treats claudemd as setup's sibling install-story subcommand (both
    // bare-word), and SetupWizard.cpp already includes
    // ClaudeMdSection.hpp as a dependency of run_setup's own CLAUDE.md
    // write path — no new include, just a second, much smaller entry point
    // into it.
    int run_claudemd(const std::vector<std::string>& args)
    {
        bool raw = false;
        std::string workspace;
        std::string repo;
        std::string path_arg;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (args[i] == "--raw")
            {
                raw = true;
            }
            else if (args[i] == "--workspace" && i + 1 < args.size())
            {
                workspace = args[++i];
            }
            else if (args[i] == "--repo" && i + 1 < args.size())
            {
                repo = args[++i];
            }
            else if (args[i] == "--path" && i + 1 < args.size())
            {
                path_arg = args[++i];
            }
            else
            {
                std::cerr << Brand::brand_command("claudemd: unknown argument \"") << args[i] << "\"\n"
                          << "usage: " + Brand::brand_command("claudemd [--raw] [--workspace WS [--repo KEY]] [--path DIR]\n")
                          << "  --raw  print the unexpanded template ({{name}} placeholders intact)\n";
                return 2;
            }
        }
        if (raw)
        {
            std::cout << claudemd_section_text();
            return 0;
        }
        std::error_code ec;
        std::filesystem::path target = path_arg.empty() ? std::filesystem::current_path(ec) : path_from_utf8(path_arg);
        target = std::filesystem::absolute(target, ec).lexically_normal();
        const auto rendered = render_claudemd_section(build_install_context(target, workspace, repo));
        if (!rendered)
        {
            std::cerr << Brand::brand_command("claudemd: ") << rendered.error() << "\n"
                      << "  Pass --workspace WS, run it from inside a registered repo (or give --path DIR), or use --raw for the template.\n";
            return 1;
        }
        std::cout << *rendered;
        return 0;
    }

    int run_setup(const std::vector<std::string>& args)
    {
        return run_setup(args, SetupSeams{});
    }

    int run_setup(const std::vector<std::string>& args, const SetupSeams& seams)
    {
        auto parsed = parse_setup_args(args);
        if (!parsed)
        {
            return 1;
        }
        SetupArgs setup = std::move(*parsed);

        if (setup.project_root.empty())
        {
            std::error_code cwd_ec;
            setup.project_root = std::filesystem::current_path(cwd_ec).string();
            if (cwd_ec)
            {
                std::cerr << kSetupPrefix << "could not resolve the current directory; pass --project-root explicitly" << std::endl;
                return 1;
            }
        }
        const std::filesystem::path project_root{setup.project_root};
        const std::string mcp_json_path = setup.mcp_json_path.empty() ? (project_root / ".mcp.json").string() : setup.mcp_json_path;
        const std::string claude_md_path = setup.claude_md_path.empty() ? (project_root / "CLAUDE.md").string() : setup.claude_md_path;
        const std::string claude_settings_path =
            setup.claude_settings_path.empty() ? (project_root / ".claude" / "settings.json").string() : setup.claude_settings_path;

        // Step 1: detect before asking anything.
        const auto state = detect_setup_state(setup.project_root, mcp_json_path, claude_md_path, claude_settings_path);
        print_detected_state(state);

        // Step 2: what is this machine?
        auto resolved_roles = resolve_role(setup);
        if (!resolved_roles)
        {
            return 1;
        }
        const SetupRoles roles = *resolved_roles;

        // The roots the local .mcp.json will hold, decided -- and refused -- here,
        // before the model-host, storage or any file write. --project-root wins: setup never binds a project that holds
        // its own store (its .kaarne/kaarne.db, or a source checkout) to another one, whether the other value comes from a
        // private KAARNE_HOME or from a KAARNE_REPO_ROOT the existing file carries (the writer would keep it).
        std::string mcp_repo_root;     // the value passed to write_mcp_json_stdio ("" = leave the key alone)
        std::string mcp_repo_root_out; // what the written file will hold, and why
        if (!setup.no_mcp_json && roles.local)
        {
            const ConfigRepoRoot decided = generated_config_repo_root(project_root);
            mcp_repo_root = decided.value;
            const std::string kept = decided.value.empty() ? read_mcp_json_stdio_roots(mcp_json_path).repo_root : std::string();
            const std::string written = decided.value.empty() ? kept : decided.value;
            const std::string why = !decided.value.empty()
                ? (decided.source == "KAARNE_HOME" ? "from KAARNE_HOME" : "the profile folder: no KAARNE_ root variable, and the project holds no store")
                : "kept from the existing " + mcp_json_path;
            if (!written.empty() && !decided.own_store.empty() && !same_directory(path_from_utf8(written), project_root))
            {
                const std::string fix = decided.value.empty() ? "remove env.KAARNE_REPO_ROOT from " + mcp_json_path + " and run setup again"
                                                              : "unset KAARNE_HOME for this run, or pass the --project-root that holds that database";
                std::cerr << kSetupPrefix << "refusing to write KAARNE_REPO_ROOT = " << written << " (" << why << ") into " << mcp_json_path
                          << ": sessions would open " << database_path_for_root(written) << ", but the project root " << setup.project_root << " "
                          << decided.own_store << " -- " << fix << "; nothing written" << std::endl;
                return 1;
            }
            const std::string opens = database_path_for_root(written.empty() ? setup.project_root : written);
            mcp_repo_root_out = written.empty() ? "(not written); sessions open " + opens
                                                : written + " (" + why + "); sessions open " + opens;
        }

        // model-host: detect, show the report, write the starter model-host.json behind a diff and
        // consent. Done before any other role writes, so a named error here leaves everything untouched.
        bool model_host_config_ready = false;
        std::filesystem::path model_host_config_path;
        if (roles.model_host)
        {
            model_host_config_path = setup.model_host_config.empty()
                ? Orchestrator::kaarne_home_dir() / std::string(ModelHost::kConfigFileName)
                : path_from_utf8(setup.model_host_config);
            if (const auto stop = model_host_step(setup, model_host_config_path, seams.detect_options, model_host_config_ready))
            {
                return *stop;
            }
        }

        // Where the database lives -- right after the role step, in
        // both modes, before any other write, so a refused DSN, an environment override or a failed
        // check stops (--yes) before anything else is written.
        if (const auto stop = storage_step(setup))
        {
            return *stop;
        }

        // Step 3 (client role only): resolve
        // url/token, then probe live BEFORE writing anything.
        std::optional<ClientProbeResult> probe;
        if (roles.client)
        {
            if (setup.url.empty())
            {
                if (setup.yes)
                {
                    std::cerr << kSetupPrefix << "--url is required together with --yes for --role client" << std::endl;
                    return 1;
                }
                setup.url = prompt_line("Server URL (e.g. http://kaarne-server:8420)", "");
            }
            if (setup.token.empty())
            {
                setup.token = getenv_string(setup.token_env.c_str()).value_or("");
            }
            if (setup.token.empty())
            {
                if (setup.yes)
                {
                    std::cerr << kSetupPrefix << "--token (or " << setup.token_env << " in the environment) is required together with --yes for --role client"
                              << std::endl;
                    return 1;
                }
                setup.token = prompt_line("Token (or set " + setup.token_env + " in the environment instead)", "");
            }
            if (setup.url.empty() || setup.token.empty())
            {
                std::cerr << kSetupPrefix << "--role client needs both a server URL and a token" << std::endl;
                return 1;
            }

            std::cout << kSetupPrefix << "probing " << setup.url << "/api/me ...\n";
            probe = probe_client_connection(setup.url, setup.token);
            std::cout << kSetupPrefix << probe->detail << "\n";
            if (probe->outcome == ClientProbeOutcome::AuthFailed || probe->outcome == ClientProbeOutcome::Unreachable ||
                probe->outcome == ClientProbeOutcome::UnexpectedResponse)
            {
                if (setup.yes)
                {
                    // Non-interactive mode never guesses its way past a
                    // failed probe — that would mean writing a client
                    // config that's already known to be wrong. --force is
                    // the explicit, named override.
                    if (!setup.force)
                    {
                        std::cerr << kSetupPrefix << "the client probe failed and --yes was given — aborting rather than writing "
                                     "configuration blindly (fix the connection, or pass --force to write anyway)"
                                  << std::endl;
                        return 1;
                    }
                    std::cout << kSetupPrefix << "--force given — continuing despite the failed probe.\n";
                }
                else if (!confirm("Continue writing configuration anyway?", /*assume_yes=*/false))
                {
                    std::cout << kSetupPrefix << "aborted — fix the connection and re-run.\n";
                    return 1;
                }
            }
        }

        // Step 4 (the ".mcp.json" writer, per-integration
        // consent): local/client roles write .mcp.json in
        // their own shape; server role's own config isn't an MCP client
        // config at all, so it's skipped here regardless of --no-mcp-json.
        if (!setup.no_mcp_json && roles.writes_client_config())
        {
            Writer writer;
            std::string label;
            if (roles.local)
            {
                label = ".mcp.json (stdio)";
                // The stdio Kaarne opens the daemon's database, not one under this project.
                writer = [&](const std::string& path) { return write_mcp_json_stdio(path, setup.project_root, setup.command, mcp_repo_root); };
                std::cout << kSetupPrefix << label << ": KAARNE_PROJECT_ROOT = " << setup.project_root << "\n"
                          << kSetupPrefix << label << ": KAARNE_REPO_ROOT = " << mcp_repo_root_out << "\n";
            }
            else
            {
                label = ".mcp.json (http client)";
                writer = [&](const std::string& path) { return write_mcp_json_http(path, setup.url, setup.token_env); };
            }
            if (auto applied = apply_with_consent(mcp_json_path, label, setup.yes, writer); !applied)
            {
                std::cerr << kSetupPrefix << label << ": " << applied.error() << std::endl;
                return 1;
            }
        }

        // Step 5: CLAUDE.md <kaarne> section — skipped for the server role
        // (a server machine isn't presumed to be a Claude Code checkout).
        if (!setup.no_claude_md && roles.writes_client_config())
        {
            if (auto applied = apply_claude_md_with_consent(claude_md_path, setup.yes, project_root, setup.workspace, setup.repo); !applied)
            {
                std::cerr << kSetupPrefix << "CLAUDE.md: " << applied.error() << std::endl;
                return 1;
            }
        }

        // Step 6: hooks into .claude/settings.json — same role scoping as
        // CLAUDE.md above.
        if (!setup.no_hooks && roles.writes_client_config())
        {
            Writer writer = [&](const std::string& path) {
                const int rc = write_claude_settings_hooks(path, setup.workspace, setup.repo);
                if (rc != 0)
                {
                    return std::expected<void, std::string>(std::unexpected("hook merge failed (see the message above)"));
                }
                return std::expected<void, std::string>();
            };
            if (auto applied = apply_with_consent(claude_settings_path, ".claude/settings.json hooks", setup.yes, writer); !applied)
            {
                std::cerr << kSetupPrefix << "hooks: " << applied.error() << std::endl;
                return 1;
            }
        }

        // Step 6b (server role, Linux only): the systemd --user unit, filled from the shipped template
        // and written ONLY to a path the user confirmed. Never calls systemctl (the commands are printed
        // below as text). On Windows the server's service story is --detach/--stop, printed below.
        std::string written_unit_path;
        if (roles.server && !host_is_windows())
        {
            std::filesystem::path template_path;
            if (!setup.unit_template.empty())
            {
                template_path = setup.unit_template;
            }
            else
            {
                const auto exe_dir = Platform::self_exe().parent_path();
                // The unit template under its new name only (the package ships kaarned.service).
                for (const auto& candidate : {exe_dir / "service" / "systemd" / "kaarned.service", exe_dir / "packaging" / "systemd" / "kaarned.service",
                         exe_dir / "kaarned.service"})
                {
                    std::error_code ec;
                    if (std::filesystem::is_regular_file(candidate, ec) && !ec)
                    {
                        template_path = candidate;
                        break;
                    }
                }
            }
            bool template_exists = false;
            const std::string template_text = template_path.empty() ? std::string{} : read_file_or_empty(template_path, template_exists);
            if (!template_exists)
            {
                if (setup.yes)
                {
                    std::cerr << kSetupPrefix << "could not find the systemd unit template (service/systemd/kaarned.service beside the kaarne "
                                 "binary) — pass --unit-template PATH"
                              << std::endl;
                    return 1;
                }
                std::cout << kSetupPrefix << "no systemd unit template found beside the kaarne binary — skipping the unit file "
                             "(pass --unit-template PATH to use one).\n";
            }
            else
            {
                std::string unit_path_text = setup.unit_path;
                if (unit_path_text.empty())
                {
                    if (setup.yes)
                    {
                        std::cerr << kSetupPrefix << "--unit-path is required together with --yes for --role server on Linux "
                                     "(e.g. ~/.config/systemd/user/kaarned.service); setup will not guess where to write the unit"
                                  << std::endl;
                        return 1;
                    }
                    const auto home = getenv_string("HOME").value_or("");
                    if (home.empty())
                    {
                        std::cerr << kSetupPrefix << "HOME is not set — pass --unit-path PATH for the systemd unit" << std::endl;
                        return 1;
                    }
                    unit_path_text = prompt_line("Where should the systemd user unit be written?", default_user_unit_path(home).string());
                }
                const auto self = Platform::self_exe();
                std::error_code abs_ec;
                const auto abs_root = std::filesystem::absolute(project_root, abs_ec);
                const SystemdUnitValues values = systemd_unit_values(
                    self.string(), self.parent_path().string(), std::to_string(setup.port), "127.0.0.1", abs_ec ? setup.project_root : abs_root.string());
                auto filled = fill_systemd_unit(template_text, values);
                if (!filled)
                {
                    std::cerr << kSetupPrefix << "systemd unit: " << filled.error() << std::endl;
                    return 1;
                }
                std::cout << "\n----- systemd user unit (" << unit_path_text << ") -----\n" << *filled << "-----------------------------------------------------------------\n";
                if (confirm("Write this to " + unit_path_text + "?", setup.yes))
                {
                    if (auto written = write_systemd_unit(template_text, values, unit_path_text); !written)
                    {
                        std::cerr << kSetupPrefix << "systemd unit: " << written.error() << std::endl;
                        return 1;
                    }
                    written_unit_path = unit_path_text;
                    std::cout << kSetupPrefix << "wrote " << unit_path_text << "\n";
                }
                else
                {
                    std::cout << kSetupPrefix << "skipped the systemd unit (declined).\n";
                }
            }
        }

        // Step 6c (dashboard role): kaarne-desktop.json beside the desktop shell, when the shell is
        // there; otherwise say so and skip (not an error). The shell reads ONLY
        // kaarne-desktop.json (desktop/src-tauri/src/main.rs CONFIG_FILE_NAMES); an old-named file an
        // older setup wrote is left as it is and named in one line.
        if (roles.dashboard)
        {
            const std::filesystem::path desktop_dir =
                setup.desktop_dir.empty() ? Platform::self_exe().parent_path() : std::filesystem::path(setup.desktop_dir);
            const std::string desktop_config_name = std::string(Brand::kDesktopBinaryName) + ".json";
            if (!has_desktop_shell(desktop_dir))
            {
                std::cout << kSetupPrefix << "dashboard — no desktop shell (" << Brand::kDesktopBinaryName << ") found in " << desktop_dir.string()
                          << ", so " << desktop_config_name << " was not written. Put the desktop shell next to the " << Brand::kBinaryName
                          << " binary and re-run "
                             "`" << Brand::kProductName << " setup --role dashboard`; meanwhile the dashboard is reachable in a browser at the server URL.\n";
            }
            else
            {
                if (setup.url.empty())
                {
                    if (roles.server)
                    {
                        setup.url = "http://127.0.0.1:" + std::to_string(setup.port);
                    }
                    else if (setup.yes)
                    {
                        std::cerr << kSetupPrefix << "--url is required together with --yes for --role dashboard (without the server role)"
                                  << std::endl;
                        return 1;
                    }
                    else
                    {
                        setup.url = prompt_line("Server URL for the dashboard", "http://127.0.0.1:" + std::to_string(setup.port));
                    }
                }
                if (setup.url.empty())
                {
                    std::cerr << kSetupPrefix << "--role dashboard needs a server URL" << std::endl;
                    return 1;
                }
                Writer writer = [&](const std::string& path) { return write_desktop_config(path, setup.url); };
                if (auto applied = apply_with_consent((desktop_dir / desktop_config_name).string(), desktop_config_name, setup.yes, writer);
                    !applied)
                {
                    std::cerr << kSetupPrefix << desktop_config_name << ": " << applied.error() << std::endl;
                    return 1;
                }
            }
        }

        // seed the shipped default profiles / briefs. Only machines that hold the
        // database and the project's .kaarne folder (local, server) — a client's profiles live on its server.
        // Interactive: each is offered (when the package carries it) behind a dry-run diff + consent. Under
        // --yes: only with the explicit --seed-profiles / --seed-briefs flag, never a guess.
        if (!roles.local && !roles.server)
        {
            if (setup.seed_profiles || setup.seed_briefs)
            {
                std::cout << kSetupPrefix << "--seed-profiles/--seed-briefs apply to the local and server roles (they hold the database and "
                             "the project's .kaarne folder) — skipped for this role set; run `" << Brand::kProductName << " setup --role server` (or local) on that machine.\n";
            }
        }
        else
        {
            const bool explicit_profiles = setup.seed_profiles;
            const bool explicit_briefs = setup.seed_briefs;

            std::filesystem::path profiles_dir;
            bool want_profiles = explicit_profiles;
            if (explicit_profiles || !setup.yes)
            {
                profiles_dir = locate_shipped_dir(setup.profiles_dir, "profiles");
                if (profiles_dir.empty() && explicit_profiles)
                {
                    std::cerr << kSetupPrefix << "--seed-profiles: the shipped profiles folder was not found beside the kaarne binary — pass "
                                 "--profiles-dir DIR"
                              << std::endl;
                    return 1;
                }
                if (!profiles_dir.empty() && !explicit_profiles)
                {
                    want_profiles = confirm("Seed the default role profiles (Chief, Overseer, Implementer, ...) into a workspace? A dry-run diff is shown first", false);
                }
            }
            if (want_profiles)
            {
                std::string workspace = setup.workspace;
                if (workspace.empty())
                {
                    if (setup.yes)
                    {
                        std::cerr << kSetupPrefix << "--seed-profiles needs --workspace WS together with --yes (setup will not guess the workspace)"
                                  << std::endl;
                        return 1;
                    }
                    workspace = prompt_line("Workspace slug to seed the profiles into (empty = skip)", "");
                }
                if (!workspace.empty() && !seed_profiles_step(workspace, profiles_dir, setup.yes) && explicit_profiles)
                {
                    return 1;
                }
            }

            std::filesystem::path briefs_dir;
            bool want_briefs = explicit_briefs;
            if (explicit_briefs || !setup.yes)
            {
                briefs_dir = locate_shipped_dir(setup.briefs_dir, "briefs");
                if (briefs_dir.empty() && explicit_briefs)
                {
                    std::cerr << kSetupPrefix << "--seed-briefs: the shipped briefs folder was not found beside the kaarne binary — pass --briefs-dir DIR"
                              << std::endl;
                    return 1;
                }
                if (!briefs_dir.empty() && !explicit_briefs)
                {
                    want_briefs = confirm("Copy the default worker/verifier briefs into " + (project_root / Brand::kHomeDirName / "briefs").string() + "? A listing is shown first", false);
                }
            }
            if (want_briefs && !seed_briefs_step(briefs_dir, project_root, setup.yes) && explicit_briefs)
            {
                return 1;
            }
        }

        // Step 7: next steps.
        std::cout << "\n" << kSetupPrefix << "done. Next steps —\n";
        if (roles.local)
        {
            std::cout << "  Index your first repo:\n"
                       << "    kaarne-index --workspace WS --repo KEY --extension .cpp path/to/repo\n";
        }
        if (roles.client)
        {
            if (probe && probe->outcome == ClientProbeOutcome::NoPrincipals)
            {
                std::cout << "  On the server: " + Brand::brand_command("--add-principal <slug> --admin\n")
                           << "  Then re-run `" << Brand::kProductName << " setup --role client --url " << setup.url << " --token <token>`.\n";
            }
            else
            {
                std::cout << "  You're set — reload your MCP client to pick up the new .mcp.json.\n";
            }
        }
        if (roles.server)
        {
            std::cout << server_next_steps_text(setup.port, host_is_windows(), written_unit_path);
        }
        if (roles.model_host)
        {
            if (model_host_config_ready)
            {
                const std::string config_arg = setup.model_host_config.empty() ? std::string{} : " --config " + utf8_string(model_host_config_path);
                std::cout << "  Model host: " << utf8_string(model_host_config_path) << " is ready. Start it (detached) with:\n"
                          << "    " << setup.command << " model-host run --detach" << config_arg << "\n"
                          << "  Check on it or stop it with `" << setup.command << " model-host status` / `" << setup.command << " model-host stop`.\n";
            }
            else
            {
                std::cout << "  Model host: no model-host.json was written, so there is nothing to start yet. Re-run `" << Brand::kProductName << " setup --role model-host` "
                             "when you want it, or write " << utf8_string(model_host_config_path) << " by hand (see `" + Brand::brand_command("model-host detect`).\n");
            }
        }
        if (roles.dashboard)
        {
            std::cout << "  Dashboard: start kaarne-desktop (or open the server URL in a browser) and sign in with a principal token.\n";
        }
        if (roles.local && roles.server && roles.dashboard && roles.model_host)
        {
            std::cout << "  Start everything (daemon, model host, desktop window) with `" << setup.command << " desktop`.\n";
        }

        return 0;
    }
} // namespace kaarne
