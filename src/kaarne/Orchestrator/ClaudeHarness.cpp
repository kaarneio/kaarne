// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ClaudeHarness.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/Orchestrator/CodexHarness.hpp" // kKaarneMcpServerName, the one Kaarne server name

#include "kaarne/ClaudeMdSection.hpp" // claude_foreign_section_text
#include "kaarne/Env.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Utf8Path.hpp"

#include <fstream>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

namespace kaarne::Orchestrator
{
    std::string build_claude_command_line(
        std::optional<std::string_view> resume_session_id,
        std::optional<std::string_view> model,
        std::optional<std::string_view> permission_mode,
        std::optional<std::string_view> effort,
        bool enable_permission_prompts,
        std::optional<std::string_view> system_prompt,
        std::optional<std::string_view> append_system_prompt,
        std::optional<std::string_view> mcp_config_json)
    {
        return Platform::render_windows_command_line(build_claude_command_spec(resume_session_id, model, permission_mode, effort,
            enable_permission_prompts, system_prompt, append_system_prompt, mcp_config_json));
    }

    Platform::CommandSpec build_claude_command_spec(
        std::optional<std::string_view> resume_session_id,
        std::optional<std::string_view> model,
        std::optional<std::string_view> permission_mode,
        std::optional<std::string_view> effort,
        bool enable_permission_prompts,
        std::optional<std::string_view> system_prompt,
        std::optional<std::string_view> append_system_prompt,
        std::optional<std::string_view> mcp_config_json)
    {
        // An argv. Short token values keep the legacy
        // quote_if_needed convention
        // (WindowsQuoting::wrap_if_needed: wrapped in bare quotes only when
        // holding a space, tab or quote -- defensive insurance for opaque
        // ids/model names, never a full escaper); the free-form system
        // prompts keep their CommandLineToArgvW-exact quoting
        // (WindowsQuoting::argv) because they can
        // legitimately contain quotes, backslashes and newlines.
        Platform::CommandSpec spec;
        spec.program = "claude";
        spec.windows_quoting = Platform::WindowsQuoting::wrap_if_needed;
        const auto token = [&spec](std::string_view value) { spec.args.emplace_back(std::string(value)); };
        const auto free_text = [&spec](std::string_view value) {
            spec.args.emplace_back(std::string(value), Platform::WindowsQuoting::argv);
        };

        // --verbose is not optional here: `claude -p --output-format
        // stream-json` without it refuses to
        // start at all — "Error: When using --print,
        // --output-format=stream-json requires --verbose" — printed to
        // its own stdout/stderr and the process exits immediately, before
        // producing a single real event. Matches the flag order used by
        // claude-agent-sdk invocations
        // (--output-format stream-json --verbose --input-format
        // stream-json).
        for (const char* fixed : {"-p", "--output-format", "stream-json", "--verbose", "--input-format", "stream-json"})
        {
            token(fixed);
        }
        if (resume_session_id && !resume_session_id->empty())
        {
            token("--resume");
            token(*resume_session_id);
        }
        if (model && !model->empty())
        {
            token("--model");
            token(*model);
        }
        if (permission_mode && !permission_mode->empty())
        {
            token("--permission-mode");
            token(*permission_mode);
        }
        else if (enable_permission_prompts)
        {
            // See this function's own header comment on `enable_permission_prompts`
            // — "default" is the one mode known to route a risky call through the permission-prompt tool, not a guess.
            token("--permission-mode");
            token("default");
        }
        if (effort && !effort->empty())
        {
            token("--effort");
            token(*effort);
        }
        if (enable_permission_prompts)
        {
            token("--permission-prompt-tool");
            token(mcp_tool_name("permission_prompt"));
        }
        if (system_prompt && !system_prompt->empty())
        {
            // REPLACES the harness's own default system prompt (the one
            // written for Claude's own agentic capabilities) rather than
            // appending to it — --append-system-prompt is the append-
            // shaped sibling flag, deliberately not used here. Full
            // escaping: unlike every other flag value above, this is
            // free-form text that can legitimately contain quotes/newlines.
            token("--system-prompt");
            free_text(*system_prompt);
        }
        if (append_system_prompt && !append_system_prompt->empty())
        {
            // The additive channel (instruction mode
            // "append"): independent of the --system-prompt base override,
            // same full escaping.
            token("--append-system-prompt");
            free_text(*append_system_prompt);
        }
        if (mcp_config_json && !mcp_config_json->empty())
        {
            // ALWAYS LAST. `--mcp-config <configs...>` is
            // variadic -- any later non-flag token would be read as one more
            // config path. Inline JSON, argv-quoted: Claude
            // is spawned directly (CreateProcessW, no cmd.exe), so the JSON's
            // `"` and `\` are the only characters that need escaping.
            token("--mcp-config");
            free_text(*mcp_config_json);
        }
        return spec;
    }

    std::string encode_stream_json_user_message(std::string_view text, const std::vector<UserImageAttachment>& images)
    {
        // No images -> the original plain-string content, byte-for-byte
        // (every existing caller and test keeps its exact shape). With
        // images, content is the Messages API's block array — images
        // first (the API docs' own recommended ordering), then the text,
        // which is omitted entirely when empty rather than sent as a
        // zero-length text block.
        nlohmann::json content;
        if (images.empty())
        {
            content = std::string(text);
        }
        else
        {
            content = nlohmann::json::array();
            for (const auto& image : images)
            {
                content.push_back({
                    {"type", "image"},
                    {"source", {{"type", "base64"}, {"media_type", image.media_type}, {"data", image.data}}},
                });
            }
            if (!text.empty())
            {
                content.push_back({{"type", "text"}, {"text", std::string(text)}});
            }
        }
        nlohmann::json message{
            {"type", "user"},
            {"message", {{"role", "user"}, {"content", std::move(content)}}},
        };
        return message.dump() + "\n";
    }

    std::size_t base64_decoded_size(std::string_view base64)
    {
        if (base64.empty())
        {
            return 0;
        }
        std::size_t padding = 0;
        if (base64.size() >= 1 && base64[base64.size() - 1] == '=')
        {
            ++padding;
        }
        if (base64.size() >= 2 && base64[base64.size() - 2] == '=')
        {
            ++padding;
        }
        const std::size_t raw = (base64.size() / 4) * 3;
        return raw > padding ? raw - padding : 0;
    }

    std::string encode_control_request_interrupt(std::string_view request_id)
    {
        nlohmann::json message{
            {"type", "control_request"},
            {"request_id", std::string(request_id)},
            {"request", {{"subtype", "interrupt"}}},
        };
        return message.dump() + "\n";
    }

    std::optional<ClaudeControlResponse> parse_claude_control_response(std::string_view line)
    {
        // Cheap pre-filter: almost every stdout line is an ordinary stream
        // event, never worth a full parse.
        if (line.find("\"control_response\"") == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto frame = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (!frame.is_object())
        {
            return std::nullopt;
        }
        const auto type = frame.find("type");
        if (type == frame.end() || !type->is_string() || type->get<std::string>() != "control_response")
        {
            return std::nullopt;
        }
        const auto response = frame.find("response");
        if (response == frame.end() || !response->is_object())
        {
            return std::nullopt;
        }
        const auto request_id = response->find("request_id");
        const auto subtype = response->find("subtype");
        if (request_id == response->end() || !request_id->is_string() || subtype == response->end() || !subtype->is_string())
        {
            return std::nullopt;
        }
        return ClaudeControlResponse{.request_id = request_id->get<std::string>(), .subtype = subtype->get<std::string>()};
    }

    // ---------------------------------------------------------------------
    // Claude launch overrides (see the header).
    // ---------------------------------------------------------------------

    std::expected<std::string, std::string> claude_mcp_config_json(const ClaudeMcpLaunchConfig& config)
    {
        if (config.command.empty())
            return std::unexpected(std::string("the Kaarne MCP server command is empty"));
        if (config.project_root.empty())
            return std::unexpected(std::string("the Kaarne MCP project root (the session's working directory) is empty"));
        // The same entry write_mcp_json_stdio writes for the file route
        // (KaarneInitMcpJson.cpp): type stdio, the command, no args, the
        // project root and (when known) the repo root as env. No credential:
        // identity and the daemon token reach the nested Kaarne through the
        // env Claude itself hands every stdio server.
        nlohmann::json env = nlohmann::json::object();
        env["KAARNE_PROJECT_ROOT"] = config.project_root;
        if (!config.repo_root.empty())
            env["KAARNE_REPO_ROOT"] = config.repo_root;
        nlohmann::json servers = nlohmann::json::object();
        servers[std::string(kKaarneMcpServerName)] =
            nlohmann::json{{"type", "stdio"}, {"command", config.command}, {"args", nlohmann::json::array()}, {"env", std::move(env)}};
        const nlohmann::json root{{"mcpServers", std::move(servers)}};
        std::string text;
        try
        {
            text = root.dump(); // compact; std::map keys -> sorted, deterministic
        }
        catch (const nlohmann::json::type_error&)
        {
            return std::unexpected(std::string("a Kaarne MCP path is not valid UTF-8"));
        }
        if (text.size() > kClaudeMcpConfigJsonMax)
            return std::unexpected("the injected Kaarne MCP configuration is " + std::to_string(text.size()) +
                                   " characters, over the limit of " + std::to_string(kClaudeMcpConfigJsonMax));
        return text;
    }

    namespace
    {
        // Does `candidate` (an existing regular file) declare the Kaarne server
        // as an object under the active key? Live
        // configuration takes the active key only, so a file that declares only
        // the old key does not count and the session gets the injected entry.
        // A non-throwing parse: invalid JSON (or an unreadable file) simply does
        // not declare it.
        [[nodiscard]] bool claude_mcp_json_declares_kaarne(const std::filesystem::path& candidate)
        {
            std::ifstream in(candidate, std::ios::binary);
            if (!in)
                return false;
            std::ostringstream text;
            text << in.rdbuf();
            const auto parsed = nlohmann::json::parse(text.str(), nullptr, /*allow_exceptions=*/false);
            if (!parsed.is_object())
                return false;
            const auto servers = parsed.find("mcpServers");
            if (servers == parsed.end() || !servers->is_object())
                return false;
            const auto kaarne = servers->find(std::string(Brand::kMcpConfigKey));
            return kaarne != servers->end() && kaarne->is_object();
        }
    } // namespace

    ClaudeKaarneMcpConfig find_claude_kaarne_mcp_config(const std::filesystem::path& dir)
    {
        ClaudeKaarneMcpConfig result;
        if (dir.empty())
            return result;
        std::error_code ec;
        auto at = std::filesystem::absolute(dir, ec);
        if (ec)
            return result;
        // Claude's own discovery: every level from the directory to the
        // filesystem root, NO .git stop (unlike the Codex
        // walker, walk_project_codex_configs). Same 32-level cap as that walker.
        // ~/.claude.json and a settings file's enabled/disabledMcpjsonServers
        // are deliberately not consulted (see the header).
        for (int depth = 0; depth < 32 && !at.empty(); ++depth)
        {
            const auto candidate = at / ".mcp.json";
            if (std::filesystem::is_regular_file(candidate, ec) && claude_mcp_json_declares_kaarne(candidate))
            {
                result.found = true;
                result.path = candidate;
                return result;
            }
            const auto parent = at.parent_path();
            if (parent == at)
                break;
            at = parent;
        }
        return result;
    }

    ClaudeLaunchOverridesDecision decide_claude_launch_overrides(const std::filesystem::path& working_dir)
    {
        if (working_dir.empty())
            return {}; // nothing to decide (an old row); the session launch logs the skip
        const auto found = find_claude_kaarne_mcp_config(working_dir);
        return ClaudeLaunchOverridesDecision{.inject = !found.found, .existing_config = found.path};
    }

    std::string claude_launch_overrides_notice(const std::filesystem::path& working_dir, ClaudeForeignSectionState state)
    {
        const auto dir = utf8_string(working_dir);
        // The one sentence about the instruction section.
        const char* section_sentence = " Kaarne also appended its instruction section to the session's system prompt (--append-system-prompt).";
        if (state == ClaudeForeignSectionState::SkippedEndpointPrompt)
            section_sentence = " Kaarne did not append its instruction section: the session's endpoint sets its own base system prompt, "
                               "which is left as it is.";
        else if (state == ClaudeForeignSectionState::DroppedLineCap)
            section_sentence = " Kaarne did not append its instruction section: the launch command would have exceeded 30000 characters "
                               "with it.";
        return "No Kaarne configuration was found in \"" + dir +
               "\" (no .mcp.json declaring mcpServers." + std::string(Brand::kMcpConfigKey) + " there or above; ~/.claude.json was not consulted). Kaarne injected its MCP "
               "server entry into this Claude session's launch command (--mcp-config), for this session only." +
               std::string(section_sentence) + " Kaarne wrote no Claude configuration into \"" + dir + "\" (no .mcp.json).";
    }

    std::expected<ClaudeSessionLaunch, std::string> claude_session_launch(
        const std::filesystem::path& working_dir, const ClaudeMcpLaunchConfig& config)
    {
        ClaudeSessionLaunch launch;
        if (working_dir.empty())
        {
            // Never refuse; the caller writes the skip to server.log.
            launch.skipped_no_working_dir = true;
            return launch;
        }
        if (!decide_claude_launch_overrides(working_dir).inject)
            return launch; // the file route: the launch line without injected overrides
        auto json = claude_mcp_config_json(config);
        if (!json)
            return std::unexpected("No Kaarne configuration was found in \"" + utf8_string(working_dir) +
                                   "\" and Kaarne could not inject one for this Claude session: " + json.error() +
                                   ". Launch from a Kaarne worktree or quick-chat directory, or add a .mcp.json declaring "
                                   "mcpServers." + std::string(Brand::kMcpConfigKey) + " there.");
        launch.mcp_config_json = std::move(*json);
        launch.overrides_injected = true;
        launch.directory_line = claude_launch_overrides_notice(working_dir);
        return launch;
    }

    std::expected<ClaudeSessionLaunch, std::string> claude_session_launch(const std::filesystem::path& working_dir)
    {
        ClaudeMcpLaunchConfig config;
        // The running executable -- the same resolution provisioning uses
        // for the file route (Worktree.cpp resolve_kaarne_command), so the two
        // routes cannot name different binaries.
        const auto self = Platform::self_exe();
        config.command = self.empty() ? std::string(Brand::kBinaryName) : utf8_string(self); // bare command = new name
        config.project_root = utf8_string(working_dir);
        // The database the nested Kaarne opens stays THIS process's own (the
        // same KAARNE_REPO_ROOT > KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR chain
        // a Codex session gets).
        config.repo_root = own_repo_root_env(
            brand_env("REPO_ROOT"), brand_env("PROJECT_ROOT"), getenv_string("CLAUDE_PROJECT_DIR"))
                               .value_or("");
        return claude_session_launch(working_dir, config);
    }

    std::string claude_launch_overrides_transcript_line(const std::filesystem::path& working_dir, ClaudeForeignSectionState state)
    {
        return nlohmann::json{{"type", "kaarne_context_note"}, {"phase", "claude_launch_overrides"},
            {"text", claude_launch_overrides_notice(working_dir, state)}}
            .dump();
    }

    std::string claude_launch_overrides_log_line(
        std::string_view context, const std::filesystem::path& working_dir, ClaudeForeignSectionState state)
    {
        return "claude-launch-overrides " + std::string(context) + ": " + claude_launch_overrides_notice(working_dir, state);
    }

    std::string claude_launch_overrides_skipped_log_line(std::string_view context)
    {
        return "claude-launch-overrides " + std::string(context) +
               ": no working directory is recorded for this Claude session, so Kaarne did not look for a Kaarne configuration and "
               "injected nothing (the launch command is unchanged).";
    }

    namespace
    {
        // The argv-quoted value as it sits on the CreateProcessW line (0 for empty).
        [[nodiscard]] std::size_t quoted_chars(std::string_view text)
        {
            if (text.empty())
                return 0;
            return windows_command_line_chars(Platform::quote_windows_arg(text, Platform::WindowsQuoting::argv));
        }
    } // namespace

    std::size_t windows_command_line_chars(std::string_view utf8_line)
    {
        std::size_t units = 0;
        for (const unsigned char c : utf8_line)
        {
            if ((c & 0xC0) == 0x80)
                continue;                   // a continuation byte belongs to its lead
            units += c >= 0xF0 ? 2 : 1;     // a 4-byte sequence is a UTF-16 surrogate pair
        }
        return units;
    }

    std::optional<std::string> check_claude_command_line(std::string_view line, const std::vector<ClaudeLineContributor>& contributors,
        ClaudeForeignSectionState section, std::size_t limit)
    {
        const auto total = windows_command_line_chars(line);
        if (total <= limit)
            return std::nullopt;
        const ClaudeLineContributor* largest = nullptr;
        for (const auto& contributor : contributors)
        {
            if (contributor.chars > 0 && (largest == nullptr || contributor.chars > largest->chars))
                largest = &contributor;
        }
        std::string text = "Claude launch refused: this session's launch command line would be " + std::to_string(total) +
                           " characters, over the limit of " + std::to_string(limit) +
                           " (Windows allows 32767 for one command line, and the role text, launch context, MCP configuration and "
                           "instruction section all ride on it). ";
        if (largest != nullptr)
        {
            text += "The largest part is the " + largest->name + ", " + std::to_string(largest->chars) + " characters";
            std::string others;
            for (const auto& contributor : contributors)
            {
                if (&contributor == largest || contributor.chars == 0)
                    continue;
                others += (others.empty() ? "" : ", ") + contributor.name + " " + std::to_string(contributor.chars);
            }
            if (!others.empty())
                text += "; the other parts: " + others;
            text += ". ";
        }
        if (section == ClaudeForeignSectionState::DroppedLineCap)
            text += "Kaarne's instruction section was already dropped (the line was over " + std::to_string(kClaudeCommandLineSectionCap) +
                    " characters with it) and the line is still too long. ";
        text += "Nothing is truncated for you";
        if (largest != nullptr)
            text += ": shorten the " + largest->name + " and launch again";
        text += ". Nothing was launched.";
        return text;
    }

    std::string build_claude_line_with_foreign_section(ClaudeSessionLaunch& launch, const std::filesystem::path& working_dir,
        const ResolvedLaunchInstructions& instructions, std::string_view endpoint_prompt, const ClaudeLineBuilder& build,
        const ClaudeLaunchTextParts& parts)
    {
        std::string line;
        std::string section_on_line; // the instruction section as it rode the FINAL line (empty = not on it)
        if (!launch.overrides_injected)
        {
            line = build(instructions); // a configured directory (or nothing decided): the line it always had
        }
        else if (!endpoint_prompt.empty())
        {
            // The endpoint's own base system prompt (a small local model fed
            // exactly the text its owner wrote): never add to it.
            line = build(instructions);
            launch.foreign_section = ClaudeForeignSectionState::SkippedEndpointPrompt;
            launch.foreign_section_warning =
                "Kaarne did not append its instruction section to this Claude session: its endpoint sets its own base system prompt, "
                "which Kaarne leaves as it is. The Kaarne MCP tools are still injected.";
            launch.directory_line = claude_launch_overrides_notice(working_dir, launch.foreign_section);
        }
        else
        {
            // Role/context first, the section last, on the one --append-system-prompt
            // value (replace mode: developer is empty, so the section alone becomes it,
            // and the role stays on --system-prompt).
            auto with_section = instructions;
            const auto section = kaarne::claude_foreign_section_text();
            with_section.developer = with_section.developer.empty() ? section : with_section.developer + "\n\n" + section;
            line = build(with_section);
            launch.foreign_section = ClaudeForeignSectionState::Applied;
            launch.foreign_section_warning.reset();
            section_on_line = section;
            if (line.size() > kClaudeCommandLineSectionCap)
            {
                // Drop ONLY the section (never cut text, never refuse the launch for the section's sake).
                const auto with_size = line.size();
                line = build(instructions);
                section_on_line.clear();
                launch.foreign_section = ClaudeForeignSectionState::DroppedLineCap;
                launch.foreign_section_warning =
                    "Kaarne dropped its instruction section from this Claude session's launch command: with it the command line would "
                    "have been " + std::to_string(with_size) + " characters, over the limit of " +
                    std::to_string(kClaudeCommandLineSectionCap) +
                    ". The Kaarne MCP tools and the session's role instructions are unchanged.";
            }
            launch.directory_line = claude_launch_overrides_notice(working_dir, launch.foreign_section);
        }

        // The guard -- measure the line the supervisor would spawn.
        launch.line_refusal.reset();
        if (windows_command_line_chars(line) > kClaudeCommandLineMax)
        {
            std::vector<ClaudeLineContributor> contributors;
            if (parts.role.empty() && parts.launch_context.empty())
            {
                // No split given: the role and context text is whatever the instructions carry beyond the endpoint prompt.
                const auto instruction_chars = quoted_chars(instructions.base) + quoted_chars(instructions.developer);
                const auto endpoint_chars = quoted_chars(endpoint_prompt);
                contributors.push_back({"role and launch context text", instruction_chars > endpoint_chars ? instruction_chars - endpoint_chars : 0});
            }
            else
            {
                contributors.push_back({"role text", quoted_chars(parts.role)});
                contributors.push_back({"launch context", quoted_chars(parts.launch_context)});
            }
            contributors.push_back({"endpoint system prompt", quoted_chars(endpoint_prompt)});
            contributors.push_back({"Kaarne instruction section", quoted_chars(section_on_line)});
            contributors.push_back({"Kaarne MCP configuration (--mcp-config)", quoted_chars(launch.mcp_config_json.value_or(std::string()))});
            launch.line_refusal = check_claude_command_line(line, contributors, launch.foreign_section);
        }
        return line;
    }

    std::string claude_line_refusal_log_line(std::string_view context, std::string_view refusal)
    {
        return "claude-launch-refused " + std::string(context) + ": " + std::string(refusal);
    }

    std::string claude_line_refusal_transcript_line(std::string_view refusal)
    {
        return nlohmann::json{{"type", "kaarne_context_note"}, {"phase", "claude_command_line_refused"}, {"text", std::string(refusal)}}.dump();
    }

    std::string claude_foreign_section_log_line(std::string_view context, const ClaudeSessionLaunch& launch)
    {
        if (!launch.foreign_section_warning)
            return {};
        return "claude-foreign-section " + std::string(context) + ": " + *launch.foreign_section_warning;
    }
} // namespace kaarne::Orchestrator
