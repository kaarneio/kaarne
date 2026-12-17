// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/KaarneInitHooks.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Platform/Paths.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <vector>

namespace kaarne
{
    std::string guard_hook_command(std::string_view script_name, const std::filesystem::path& install_dir)
    {
        if (!install_dir.empty())
        {
            const std::filesystem::path installed = install_dir / "hooks" / std::string(script_name);
            std::error_code ec;
            if (std::filesystem::is_regular_file(installed, ec) && !ec)
            {
                return std::string(kGuardHookInterpreter) + " \"" + installed.generic_string() + "\"";
            }
        }
        return std::string(kGuardHookInterpreter) + " \"${CLAUDE_PROJECT_DIR}/packaging/hooks/" + std::string(script_name) + "\"";
    }

    std::string guard_hook_command(std::string_view script_name)
    {
        return guard_hook_command(script_name, Platform::self_exe().parent_path());
    }

    namespace
    {
        // True for a hook entry this file writes: type mcp_tool under the active server key.
        [[nodiscard]] bool is_kaarne_mcp_tool_hook(const nlohmann::json& hook)
        {
            if (!hook.is_object() || hook.value("type", "") != "mcp_tool")
            {
                return false;
            }
            return hook.value("server", "") == Brand::kMcpConfigKey;
        }

        // The other-MCP-server search nudge's matcher: every server's
        // search-shaped tool except Kaarne's own, under the ACTIVE tool prefix
        // only (a hook matcher is live configuration).
        [[nodiscard]] std::string search_nudge_matcher()
        {
            return std::string(R"(^mcp__(?!)") + std::string(Brand::kMcpConfigKey) + R"(__)[^_]+__.*(search|query|find).*)";
        }

        // Finds the first (type="mcp_tool", server=the active key, tool=tool_name[
        // group's own "matcher" == group_matcher]) hook already present in
        // `event_array` and merges `input_patch` into its own `input` object
        // (JSON Merge Patch — sets/overwrites only the given keys, preserves
        // any others already there). This is an upgrade-in-place, not just
        // an existence check: a hook this function wrote in an OLDER
        // version (e.g. a SessionStart digest entry from before
        // `sessionId`/`trigger` existed) picks up the new fields on a
        // re-run instead of being silently left in its old shape forever,
        // which a pure "already exists, skip" check would do.
        // `group_matcher`, when non-empty, narrows the match to the group
        // carrying that exact `matcher` regex string — needed for `nudge`'s
        // several PreToolUse entries (one per matcher: memory-category,
        // other-MCP-server search-category, built-in-Grep/Glob
        // search-category), which otherwise share an identical
        // (type, server, tool) triple, and — since two of them both set
        // `input.category = "search"` on purpose, to share the SAME
        // once-per-session throttle bucket at nudge's own runtime — can't be
        // told apart by `input.category` either; each entry's own `matcher`
        // string is the one thing guaranteed unique per entry. Returns true
        // if an existing entry was found (and patched); false means the
        // caller still needs to push a brand-new group.
        // `input_action`, when non-empty, additionally requires the
        // existing hook's own `input.action` to match — the
        // consolidation makes several entries per event share the one
        // (type, server, tool="session") triple, told apart only by which
        // action their baked `input` dispatches; without this, the first
        // `session` entry in the array would swallow every upsert (the
        // same shape nudge's `group_matcher` already solves for PreToolUse,
        // discriminated on `input` here because UserPromptSubmit groups
        // carry no matcher).
        bool upsert_hook_input(
            nlohmann::json& event_array, std::string_view tool_name, const nlohmann::json& input_patch, std::string_view group_matcher = {},
            std::string_view input_action = {})
        {
            if (!event_array.is_array())
            {
                return false;
            }
            for (auto& group : event_array)
            {
                if (!group.is_object() || !group.contains("hooks") || !group.at("hooks").is_array())
                {
                    continue;
                }
                if (!group_matcher.empty() && group.value("matcher", "") != std::string(group_matcher))
                {
                    continue;
                }
                for (auto& hook : group.at("hooks"))
                {
                    if (!is_kaarne_mcp_tool_hook(hook) || hook.value("tool", "") != std::string(tool_name))
                    {
                        continue;
                    }
                    if (!input_action.empty() &&
                        (!hook.contains("input") || !hook.at("input").is_object() ||
                            hook.at("input").value("action", "") != std::string(input_action)))
                    {
                        continue;
                    }
                    if (!hook.contains("input") || !hook.at("input").is_object())
                    {
                        hook["input"] = nlohmann::json::object();
                    }
                    hook.at("input").merge_patch(input_patch);
                    return true;
                }
            }
            return false;
        }

        // The digest/session_touch → session rename is a
        // SUBTRACTIVE edit, not an upsert: upsert_hook_input matches by
        // tool name, so a renamed tool's old entries would never match and
        // a naive re-run would append `session` entries beside the stale
        // ones — every prompt then fires both old and new. Same discipline
        // as the SessionEnd `remember` removal below (the first
        // subtractive edit this file ever made): only our own
        // (type="mcp_tool", server=the active key, tool=`tool_name`) entries are
        // removed, user-authored hooks survive, emptied groups are
        // dropped, and the caller drops the event key if nothing is left.
        void remove_kaarne_hook_entries(nlohmann::json& hooks, const char* event, std::string_view tool_name)
        {
            if (!hooks.contains(event) || !hooks.at(event).is_array())
            {
                return;
            }
            nlohmann::json remaining_groups = nlohmann::json::array();
            for (const auto& group : hooks.at(event))
            {
                if (!group.is_object() || !group.contains("hooks") || !group.at("hooks").is_array())
                {
                    remaining_groups.push_back(group);
                    continue;
                }
                nlohmann::json remaining_hooks = nlohmann::json::array();
                for (const auto& hook : group.at("hooks"))
                {
                    const bool is_ours = is_kaarne_mcp_tool_hook(hook) && hook.value("tool", "") == std::string(tool_name);
                    if (!is_ours)
                    {
                        remaining_hooks.push_back(hook);
                    }
                }
                if (!remaining_hooks.empty())
                {
                    nlohmann::json kept_group = group;
                    kept_group["hooks"] = remaining_hooks;
                    remaining_groups.push_back(kept_group);
                }
            }
            if (remaining_groups.empty())
            {
                hooks.erase(event);
            }
            else
            {
                hooks[event] = remaining_groups;
            }
        }

        // A "command"-type hook has no (server, tool) pair
        // to key off the way every OTHER entry in this file does (upsert_hook_input's own match), so its entry is
        // found by the script's file name inside the command string (substring: the real entry wraps the path in
        // `${CLAUDE_PROJECT_DIR}`/quotes). ensure_command_hook below does that (and finds an other-brand spelling by suffix).

        // Each hook script has ONE file name, the kaarne-* one. Step B's
        // old-named forwarders are gone, so an entry that still names the script under another brand prefix (a
        // settings file written before the rename) names a file no checkout at this commit holds. Such an entry is
        // recognised by the script's own suffix (`-guard-git.sh` ...), never by a stored old spelling: it is THE entry
        // for that hook (no second one is added beside it) and, where the new file is there, it is re-pointed to it and
        // the line of the settings file that named it is said on stderr. A checkout that holds only the old files is
        // refused before any writer runs (Worktree.cpp refuse_checkout_without_hook_files).
        struct HookScript
        {
            std::string_view next;
        };
        constexpr HookScript kGitGuardScript{"kaarne-guard-git.sh"};
        constexpr HookScript kKillGuardScript{"kaarne-guard-kill.sh"};
        constexpr HookScript kDenialScript{"kaarne-report-denial.sh"};

        // Where a command names `script` under another brand prefix: the file-name word (begin, name) that ends in the
        // script's suffix (from its first '-') and is not script.next. nullopt when the command names none.
        struct OtherBrandName
        {
            std::size_t begin = 0;
            std::string name;
        };
        [[nodiscard]] std::optional<OtherBrandName> other_brand_name(const std::string& command, const HookScript& script)
        {
            const std::string_view suffix = script.next.substr(script.next.find('-'));
            for (auto at = command.find(suffix); at != std::string::npos; at = command.find(suffix, at + 1))
            {
                const auto end = at + suffix.size();
                if (end < command.size() && std::string_view(" \t\"'").find(command[end]) == std::string_view::npos)
                {
                    continue; // not the end of a word (e.g. "-guard-git.sh.bak")
                }
                const auto separator = at == 0 ? std::string::npos : command.find_last_of("/\\\"' \t", at - 1);
                const auto begin = separator == std::string::npos ? 0 : separator + 1;
                if (begin < at && command.compare(begin, end - begin, script.next) != 0)
                {
                    return OtherBrandName{begin, command.substr(begin, end - begin)};
                }
            }
            return std::nullopt;
        }

        // One re-pointed entry: the other-brand file name it held and the file name it holds now.
        struct RepointedName
        {
            std::string from;
            std::string to;
        };

        // Says, on stderr, which line of `settings_path` named each re-pointed file name (`raw` = the file's text as
        // read, before the write). Lines are found in file order per name, so two entries naming the same old file
        // get two different lines.
        void say_repointed_lines(const std::string& settings_path, const std::string& raw, const std::vector<RepointedName>& repointed)
        {
            std::vector<std::pair<std::string, std::size_t>> cursors;
            for (const RepointedName& entry : repointed)
            {
                auto cursor = std::find_if(cursors.begin(), cursors.end(), [&](const auto& c) { return c.first == entry.from; });
                if (cursor == cursors.end())
                {
                    cursors.emplace_back(entry.from, 0);
                    cursor = std::prev(cursors.end());
                }
                const auto at = raw.find(entry.from, cursor->second);
                std::string line = "?";
                if (at != std::string::npos)
                {
                    cursor->second = at + entry.from.size();
                    line = std::to_string(1 + std::count(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
                }
                std::cerr << "[kaarne] " << settings_path << " line " << line << ": the hook entry named " << entry.from
                          << ", a hook file name this build no longer ships (no forwarder is left); fix that line to name " << entry.to
                          << " -- this run re-pointed it and added no second entry" << std::endl;
            }
        }

        // The project a settings file belongs to (<project>/.claude/<file>.json), empty for any other shape.
        [[nodiscard]] std::filesystem::path project_dir_of(const std::string& settings_path)
        {
            const std::filesystem::path path(settings_path);
            return path.parent_path().filename() == ".claude" ? path.parent_path().parent_path() : std::filesystem::path();
        }

        // True when a hook command for `name` would find its file: beside the install (guard_hook_command's first
        // choice) or in the project's packaging/hooks.
        [[nodiscard]] bool hook_script_present(std::string_view name, const std::filesystem::path& project_dir)
        {
            std::error_code ec;
            const std::filesystem::path install_dir = Platform::self_exe().parent_path();
            if (!install_dir.empty() && std::filesystem::is_regular_file(install_dir / "hooks" / std::string(name), ec) && !ec)
            {
                return true;
            }
            ec.clear();
            return !project_dir.empty() && std::filesystem::is_regular_file(project_dir / "packaging" / "hooks" / std::string(name), ec) && !ec;
        }

        // The path a hook command names for the script `name`: the quoted string (or, unquoted, the word) that holds
        // it, with a leading `${CLAUDE_PROJECT_DIR}` / `$CLAUDE_PROJECT_DIR` read as `project_dir`. Empty when it
        // cannot be resolved here (a relative path, another variable, the project macro without a project): such an
        // entry is judged by file name only, as before.
        [[nodiscard]] std::optional<std::filesystem::path> named_hook_path(
            const std::string& command, std::string_view name, const std::filesystem::path& project_dir)
        {
            const auto at = command.find(name);
            if (at == std::string::npos)
            {
                return std::nullopt;
            }
            const auto end = at + name.size();
            std::size_t begin = 0;
            if (std::count(command.begin(), command.begin() + static_cast<std::ptrdiff_t>(at), '"') % 2 == 1)
            {
                begin = command.rfind('"', at) + 1;
            }
            else
            {
                const auto space = command.find_last_of(" \t'", at);
                begin = space == std::string::npos ? 0 : space + 1;
            }
            std::string token = command.substr(begin, end - begin);
            for (const std::string_view macro : {std::string_view("${CLAUDE_PROJECT_DIR}"), std::string_view("$CLAUDE_PROJECT_DIR")})
            {
                if (token.starts_with(macro))
                {
                    if (project_dir.empty())
                    {
                        return std::nullopt;
                    }
                    token = project_dir.generic_string() + token.substr(macro.size());
                    break;
                }
            }
            if (token.find('$') != std::string::npos)
            {
                return std::nullopt;
            }
            std::filesystem::path path(token);
            if (!path.is_absolute())
            {
                return std::nullopt;
            }
            return path;
        }

        // Exactly one command hook for `script` in `event_array` (groups under `matcher_value`; "" = a group with no
        // matcher). An entry naming the script's file name, or the same script under another brand prefix
        // (other_brand_name), counts. The first such entry is kept and, when the checkout (or install) holds the file,
        // re-pointed: an entry naming the other-brand file gets the kaarne-* name (recorded in `repointed`, so the
        // caller can say which line it was), and an entry whose named path (resolved, see named_hook_path) does not
        // exist is rewritten to guard_hook_command -- decided by the path the entry names, not by whether a file of
        // that name exists somewhere else. Any further entry for the same script under the same matcher is removed (a
        // group left empty by that goes too). No entry: a new group naming the file is added.
        void ensure_command_hook(nlohmann::json& event_array, std::string_view matcher_value, const HookScript& script,
            const std::filesystem::path& project_dir, int timeout, std::vector<RepointedName>& repointed)
        {
            const bool present = hook_script_present(script.next, project_dir);
            bool kept = false;
            for (auto group = event_array.begin(); group != event_array.end();)
            {
                if (!group->is_object() || group->value("matcher", "") != std::string(matcher_value) || !group->contains("hooks") ||
                    !group->at("hooks").is_array())
                {
                    ++group;
                    continue;
                }
                auto& hooks = group->at("hooks");
                bool removed = false;
                for (auto hook = hooks.begin(); hook != hooks.end();)
                {
                    if (!hook->is_object() || hook->value("type", "") != "command")
                    {
                        ++hook;
                        continue;
                    }
                    std::string command = hook->value("command", "");
                    const bool names_next = command.find(script.next) != std::string::npos;
                    const auto other = names_next ? std::nullopt : other_brand_name(command, script);
                    if (!names_next && !other)
                    {
                        ++hook;
                        continue;
                    }
                    if (kept)
                    {
                        hook = hooks.erase(hook);
                        removed = true;
                        continue;
                    }
                    kept = true;
                    if (present)
                    {
                        if (other)
                        {
                            command.replace(other->begin, other->name.size(), script.next);
                            repointed.push_back(RepointedName{other->name, std::string(script.next)});
                        }
                        std::error_code ec;
                        if (const auto named = named_hook_path(command, script.next, project_dir);
                            named && !(std::filesystem::is_regular_file(*named, ec) && !ec))
                        {
                            command = guard_hook_command(script.next);
                        }
                        (*hook)["command"] = command;
                    }
                    ++hook;
                }
                if (removed && hooks.empty())
                {
                    group = event_array.erase(group);
                    continue;
                }
                ++group;
            }
            if (kept)
            {
                return;
            }
            nlohmann::json group = nlohmann::json::object();
            if (!matcher_value.empty())
            {
                group["matcher"] = std::string(matcher_value);
            }
            group["hooks"] = nlohmann::json::array({nlohmann::json{
                {"type", "command"},
                {"command", guard_hook_command(script.next)},
                {"timeout", timeout},
            }});
            event_array.push_back(std::move(group));
        }

        // The two PreToolUse guard groups (the git guard, the kill guard),
        // shared by write_claude_settings_hooks'
        // include_guard block and write_claude_guard_hooks — one place for
        // the matcher/command/timeout shapes, so the two writers can never
        // drift. Idempotent per guard via ensure_command_hook's file-name match.
        //
        // `type: "command"` (not `mcp_tool`): the check has to run even if
        // this session's own nested Kaarne MCP server is unreachable/still
        // connecting, and it has to be able to `exit 2` to actually BLOCK
        // the tool call. For a command hook from .claude/settings.local.
        // json under Git Bash, `${CLAUDE_PROJECT_DIR}` is set to the session's
        // project dir in forward-slash form, and the hook's exit 2 blocks the
        // Bash call (see write_claude_guard_hooks' header comment).
        //
        // Kill guard: denies name/filter-
        // based kills and any kill of a console host / desktop / browser /
        // IDE, of this session's own ancestors, or of a shared-name process
        // this session did not spawn; its matcher also covers the
        // PowerShell tool; no role exemption lives in the script.
        void add_guard_hook_groups(nlohmann::json& hooks, bool git_guard, bool kill_guard, const std::filesystem::path& project_dir,
            std::vector<RepointedName>& repointed)
        {
            if (!hooks.contains("PreToolUse") || !hooks.at("PreToolUse").is_array())
            {
                hooks["PreToolUse"] = nlohmann::json::array();
            }
            auto& pre_tool_use = hooks.at("PreToolUse");

            constexpr std::string_view kBashMatcher = R"(^Bash$)";
            if (git_guard)
            {
                ensure_command_hook(pre_tool_use, kBashMatcher, kGitGuardScript, project_dir, 10, repointed);
            }

            constexpr std::string_view kKillGuardMatcher = R"(^(Bash|PowerShell)$)";
            if (kill_guard)
            {
                ensure_command_hook(pre_tool_use, kKillGuardMatcher, kKillGuardScript, project_dir, 15, repointed);
            }
        }

        // Builds the `repo`/`workspace` scoping fields shared by every hook
        // entry this function writes — `repo` (canonical "workspace/repo")
        // when both are given, `workspace` alone when only that is, nothing
        // when both are empty (an honest degraded install, not a broken
        // one — see this file's own top-level comment).
        void apply_scope(nlohmann::json& input, const std::string& repo_root, const std::string& workspace)
        {
            if (!repo_root.empty())
            {
                input["repo"] = repo_root;
            }
            else if (!workspace.empty())
            {
                input["workspace"] = workspace;
            }
        }
    } // namespace

    // `UserPromptSubmit` is the spine now, not `SessionStart`/`SessionEnd`:
    // it is the only hook event that reliably has an MCP client (past the
    // cold-start connection race AND before any session teardown). This
    // function writes:
    //
    // - Three `UserPromptSubmit` entries, all targeting the consolidated
    //   `session` tool (`digest`/`session_touch` are no
    //   longer registered names): action="digest" (serve, `trigger:
    //   "UserPromptSubmit"`), action="touch" (capture — SessionEnd's
    //   replacement, since that event has no MCP client context to call
    //   through and can never succeed there), and action="recall"
    //   (per-prompt memory retrieval, templating `${prompt}`).
    //   Any previously-installed `digest`/`session_touch` entries are
    //   removed subtractively FIRST (remove_kaarne_hook_entries' own
    //   comment: an upsert can't match across a rename, and appending
    //   beside stale entries would double-fire every prompt).
    // - `SessionStart`'s own digest entry stays (matcher
    //   "startup|resume|clear|compact" -- compact added, with
    //   `source: ${source}` so digest can reset the
    //   served-memory ledger --, degrades silently on cold start — it still
    //   wins the race on every mid-process fire and delivers the digest one
    //   prompt earlier there; it is the bonus path now, not the spine) —
    //   but ALSO gains `sessionId`/`trigger: "SessionStart"` now, unlike
    //   its day-1 shape: the once-per-sitting guard's "warm `/clear`
    //   (SessionStart serves -> first prompt suppressed)" overlap case
    //   only resolves if SessionStart's own call marks the guard table too.
    // - `SessionEnd`'s `remember` entry is REMOVED (subtractive — the first
    //   edit this function makes that deletes rather than adds). Leaving it
    //   would log a failed hook on every single `/exit` for a call that can
    //   never succeed (SessionEnd has no MCP client context, full stop) —
    //   that is not a documented limitation, that is noise wearing one's
    //   clothes. Only ITS OWN previously-written entry is removed (matched
    //   by (type="mcp_tool", server=the active key, tool="remember")) — an
    //   unrelated SessionEnd hook a user wrote is left alone; if removing
    //   ours empties a group entirely, the group itself is dropped too, and
    //   the `SessionEnd` key is dropped entirely if nothing is left under
    //   it.
    // - A `PreToolUse` block with two entries (other-MCP-server search-category,
    //   built-in Grep/Glob
    //   search-category — the last added after a dogfood
    //   finding caught the agent defaulting to Grep for a code-structural
    //   question `search`/`graph` should have answered) calling the new
    //   `nudge` tool — the PreToolUse steering addendum. Matcher regexes
    //   match the `clion`/`GitKraken` tool
    //   names (see kaarne_index_init_hooks_test.cpp's own regex doctest).
    //   The built-in entry's `input`
    //   also carries `pattern`/`path` so
    //   `nudge` can skip serving outside what kaarne has indexed or on a
    //   non-identifier-shaped pattern.
    // - A `PostToolUse` block, one entry:
    //   `Grep` only, calling `nudge` with `pattern`/`resultSummary` —
    //   switches `nudge` into its failure-nudge mode, a computed concrete
    //   suggestion fired only on a zero-hit identifier-shaped pattern.
    //   Deliberately unthrottled (no `sessionId`) — re-arms every
    //   qualifying failure, not once per session.
    //
    // Scope (`repo`/`workspace`), idempotence, malformed-JSON refusal, and
    // "creates the parent directory if needed" are all unchanged from the
    // day-1 shape this file started with — see the header's own comment for
    // the three scoping shapes.
    int write_claude_settings_hooks(
        const std::string& settings_path, const std::string& workspace, const std::string& repo_key, bool include_guard)
    {
        if (!repo_key.empty() && workspace.empty())
        {
            std::cerr << "kaarne-index --init --hooks: --repo without --workspace — a repo key alone can't be made canonical" << std::endl;
            return 1;
        }
        const std::string repo_root = repo_key.empty() ? std::string{} : workspace + "/" + repo_key;

        nlohmann::json config = nlohmann::json::object();
        std::string raw; // the file as read: say_repointed_lines finds the lines in it
        if (std::filesystem::exists(settings_path))
        {
            std::ifstream in(settings_path, std::ios::binary);
            std::ostringstream buffer;
            buffer << in.rdbuf();
            raw = buffer.str();
            config = nlohmann::json::parse(raw, nullptr, false);
            if (config.is_discarded())
            {
                std::cerr << "kaarne-index --init --hooks: " << settings_path << " exists but is not valid JSON — not touching it" << std::endl;
                return 1;
            }
        }

        if (!config.contains("hooks") || !config.at("hooks").is_object())
        {
            config["hooks"] = nlohmann::json::object();
        }
        auto& hooks = config.at("hooks");

        // --- The consolidation rename, subtractive FIRST.
        // Old digest/session_touch entries can never be matched by the
        // `session` upserts below (upsert matches by tool name), so they
        // are removed outright before anything new is written — otherwise
        // a re-run appends new beside stale and every prompt fires both.
        remove_kaarne_hook_entries(hooks, "SessionStart", "digest");
        remove_kaarne_hook_entries(hooks, "UserPromptSubmit", "digest");
        remove_kaarne_hook_entries(hooks, "UserPromptSubmit", "session_touch");

        // --- SessionStart: session action=digest, bonus path (unchanged
        // event/matcher; sessionId/trigger participate in the same
        // once-per-sitting guard the UserPromptSubmit entry below uses).
        nlohmann::json session_start_digest_input = nlohmann::json{
            {"action", "digest"},
            {"agentId", "${agent_id}"},
            {"hookOutput", true},
            {"sessionId", "${session_id}"},
            {"trigger", "SessionStart"},
            // The harness's SessionStart `source` (startup|resume|clear|compact)
            // -- digest resets the
            // session's served-memory ledger on compact/resume.
            {"source", "${source}"},
        };
        apply_scope(session_start_digest_input, repo_root, workspace);
        if (!hooks.contains("SessionStart") || !hooks.at("SessionStart").is_array())
        {
            hooks["SessionStart"] = nlohmann::json::array();
        }
        if (upsert_hook_input(hooks.at("SessionStart"), "session", session_start_digest_input, {}, "digest"))
        {
            // An older install fires on startup|resume|clear only;
            // add compact to that exact stock matcher (a customised matcher
            // is the user's and is left alone).
            for (auto& group : hooks.at("SessionStart"))
            {
                if (!group.is_object() || group.value("matcher", "") != "startup|resume|clear" || !group.contains("hooks") ||
                    !group.at("hooks").is_array())
                {
                    continue;
                }
                const bool ours = std::any_of(group.at("hooks").begin(), group.at("hooks").end(), [](const nlohmann::json& hook) {
                    return is_kaarne_mcp_tool_hook(hook) && hook.value("tool", "") == "session";
                });
                if (ours)
                {
                    group["matcher"] = "startup|resume|clear|compact";
                }
            }
        }
        else
        {
            hooks.at("SessionStart").push_back(nlohmann::json{
                {"matcher", "startup|resume|clear|compact"},
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "session"},
                    {"input", session_start_digest_input},
                    {"timeout", 5},
                }})},
            });
        }

        // --- UserPromptSubmit: session action=digest (serve, the spine).
        nlohmann::json prompt_digest_input = nlohmann::json{
            {"action", "digest"},
            {"agentId", "${agent_id}"},
            {"hookOutput", true},
            {"sessionId", "${session_id}"},
            {"trigger", "UserPromptSubmit"},
        };
        apply_scope(prompt_digest_input, repo_root, workspace);

        // --- UserPromptSubmit: session action=touch (capture,
        // SessionEnd's replacement).
        nlohmann::json prompt_touch_input = nlohmann::json{
            {"action", "touch"},
            {"agentId", "${agent_id}"},
            {"sessionId", "${session_id}"},
            {"cwd", "${cwd}"},
        };
        apply_scope(prompt_touch_input, repo_root, workspace);

        // --- UserPromptSubmit: session action=recall (the
        // per-prompt retrieval — the FOURTH entry, new with the
        // consolidation). `prompt` is the verify-at-implementation field;
        // the recall handler degrades to silence on a
        // literal unsubstituted "${prompt}", so a harness without the
        // field costs nothing rather than misfiring.
        nlohmann::json prompt_recall_input = nlohmann::json{
            {"action", "recall"},
            {"agentId", "${agent_id}"},
            {"hookOutput", true},
            {"sessionId", "${session_id}"},
            {"prompt", "${prompt}"},
            // recall scopes by the cwd's workspace when
            // no repo/workspace is applied below (touch's own field).
            {"cwd", "${cwd}"},
        };
        apply_scope(prompt_recall_input, repo_root, workspace);

        if (!hooks.contains("UserPromptSubmit") || !hooks.at("UserPromptSubmit").is_array())
        {
            hooks["UserPromptSubmit"] = nlohmann::json::array();
        }
        if (!upsert_hook_input(hooks.at("UserPromptSubmit"), "session", prompt_digest_input, {}, "digest"))
        {
            hooks.at("UserPromptSubmit").push_back(nlohmann::json{
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "session"},
                    {"input", prompt_digest_input},
                    {"timeout", 5},
                }})},
            });
        }
        if (!upsert_hook_input(hooks.at("UserPromptSubmit"), "session", prompt_touch_input, {}, "touch"))
        {
            hooks.at("UserPromptSubmit").push_back(nlohmann::json{
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "session"},
                    {"input", prompt_touch_input},
                    {"timeout", 5},
                }})},
            });
        }
        if (!upsert_hook_input(hooks.at("UserPromptSubmit"), "session", prompt_recall_input, {}, "recall"))
        {
            hooks.at("UserPromptSubmit").push_back(nlohmann::json{
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "session"},
                    {"input", prompt_recall_input},
                    {"timeout", 5},
                }})},
            });
        }

        // --- SessionEnd: subtractive. Remove only our own previously-
        // written (type="mcp_tool", server=the active key, tool="remember") entry;
        // an unrelated SessionEnd hook a user wrote is left untouched. If
        // removing ours empties a group, the group goes too; if nothing is
        // left under SessionEnd at all, the key itself is dropped.
        if (hooks.contains("SessionEnd") && hooks.at("SessionEnd").is_array())
        {
            nlohmann::json remaining_groups = nlohmann::json::array();
            for (const auto& group : hooks.at("SessionEnd"))
            {
                if (!group.is_object() || !group.contains("hooks") || !group.at("hooks").is_array())
                {
                    remaining_groups.push_back(group);
                    continue;
                }
                nlohmann::json remaining_hooks = nlohmann::json::array();
                for (const auto& hook : group.at("hooks"))
                {
                    const bool is_our_old_capture_hook = is_kaarne_mcp_tool_hook(hook) && hook.value("tool", "") == "remember";
                    if (!is_our_old_capture_hook)
                    {
                        remaining_hooks.push_back(hook);
                    }
                }
                if (!remaining_hooks.empty())
                {
                    nlohmann::json kept_group = group;
                    kept_group["hooks"] = remaining_hooks;
                    remaining_groups.push_back(kept_group);
                }
            }
            if (remaining_groups.empty())
            {
                hooks.erase("SessionEnd");
            }
            else
            {
                hooks["SessionEnd"] = remaining_groups;
            }
        }

        // --- PreToolUse: search nudge, one entry per matcher. Deliberately no
        // repo/workspace scoping (nudge's own reminder text is generic, not
        // project-scoped) and no agentId subagent guard (unlike digest/
        // session_touch, a subagent reaching for another server's
        // memory/search tool is exactly the moment worth nudging too — it
        // isn't writing a per-subagent record the way digest/session_touch
        // would).
        //
        // Matcher regexes: the negative lookahead excludes Kaarne's own tools
        // under the active key (search_nudge_matcher) so it never nudges against itself; `[^_]+`
        // matches the server-name segment up to the first `__`, then the
        // rest matches loosely against a small vocabulary of
        // memory-/search-shaped words. Verified against this environment's
        // real `clion` tool names (search_text/search_regex/search_symbol/
        // search_file/skill_search must match search; xdebug_*/git_* must
        // match neither) and `GitKraken` tool names — see
        // kaarne_index_init_hooks_test.cpp's own std::regex doctest.
        const std::string kSearchMatcher = search_nudge_matcher();
        // Dogfood finding ("habit defaults to Grep/Read
        // even when Kaarne's own tools are the better fit"): the original
        // PreToolUse addendum deliberately exempted Claude's own first-
        // party tools, on the reasoning that plain text/file search isn't
        // what Kaarne's `search` replaces — but real dogfooding caught the
        // agent reaching for Grep to answer a code-STRUCTURAL question
        // ("how does registration work") that `search`/`graph` were the
        // actual right tool for. Decision: extend steering to Grep/Glob
        // specifically (not Read — too broad, too many legitimate non-
        // search reasons to read a file), unconditionally (no attempt to
        // detect "is this pattern code-symbol-shaped" — non-blocking, so
        // over-triggering is low-cost), and keep it a static reminder (not
        // a live search-and-inject) — same mechanism as the other two
        // entries, just a third matcher. Shares the SAME "search" category
        // (and therefore the same once-per-session throttle bucket in
        // `nudge`'s own runtime) as the other-MCP-server search nudge —
        // getting reminded once by a `clion` search shouldn't earn a SECOND
        // reminder from the next Grep call in the same sitting.
        constexpr std::string_view kBuiltinSearchMatcher = R"(^(Grep|Glob)$)";

        const nlohmann::json search_nudge_input =
            nlohmann::json{{"category", "search"}, {"sessionId", "${session_id}"}, {"toolName", "${tool_name}"}, {"hookOutput", true}};
        // `pattern`/`path` template from the PreToolUse hook's
        // own ${tool_input.*} fields (Claude Code's own hook-doc
        // syntax) — both Grep and Glob's
        // tool schemas carry `pattern` and an optional `path`, so one
        // template works for the whole matcher. `nudge` uses these to
        // skip serving when the pattern isn't a single identifier-shaped
        // token, or the path falls outside everything kaarne has indexed
        // (see ToolsMemory.cpp's own comment on the false fire this
        // closes: nudging a Glob against the unindexed Obsidian vault).
        const nlohmann::json builtin_search_nudge_input = nlohmann::json{
            {"category", "search"},
            {"sessionId", "${session_id}"},
            {"toolName", "${tool_name}"},
            {"hookOutput", true},
            {"pattern", "${tool_input.pattern}"},
            {"path", "${tool_input.path}"},
        };

        if (!hooks.contains("PreToolUse") || !hooks.at("PreToolUse").is_array())
        {
            hooks["PreToolUse"] = nlohmann::json::array();
        }
        if (!upsert_hook_input(hooks.at("PreToolUse"), "nudge", search_nudge_input, kSearchMatcher))
        {
            hooks.at("PreToolUse").push_back(nlohmann::json{
                {"matcher", std::string(kSearchMatcher)},
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "nudge"},
                    {"input", search_nudge_input},
                    {"timeout", 5},
                }})},
            });
        }
        if (!upsert_hook_input(hooks.at("PreToolUse"), "nudge", builtin_search_nudge_input, kBuiltinSearchMatcher))
        {
            hooks.at("PreToolUse").push_back(nlohmann::json{
                {"matcher", std::string(kBuiltinSearchMatcher)},
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "nudge"},
                    {"input", builtin_search_nudge_input},
                    {"timeout", 5},
                }})},
            });
        }

        // --- PreToolUse: the git-write guard.
        // Only when `include_guard` — see this
        // function's own header comment (KaarneInitHooks.hpp) for why this
        // must never land on a human's own primary-checkout settings.json.
        // `type: "command"` (not `mcp_tool`): the check has to run even if
        // this session's own nested Kaarne MCP server is unreachable/still
        // connecting, and it has to be able to `exit 2` to actually BLOCK
        // the tool call — no `mcp_tool` hook in this file does either.
        // Shell form (not exec form) — a bare `.sh` path has no Windows
        // file association to dispatch through without a shell in front of
        // it; Claude Code's own default Windows resolution (Git Bash's
        // `sh -c`, verified against the hooks reference) can run
        // it by its shebang line same as any POSIX shell, so one script
        // covers both platforms Kaarne ships on. No `sessionId`/`agentId`
        // guard (unlike digest/session_touch): the script reads its OWN
        // identity from KAARNE_AGENT_ROLE/KAARNE_AGENT_SESSION_ID/
        // KAARNE_PROJECT_ROOT — all already in its process environment at
        // spawn (ToolsOrchestrator.cpp's launch action, ApiRoutes.cpp's
        // launch/respawn sites) — never from a templated hook field.
        std::vector<RepointedName> repointed;
        if (include_guard)
        {
            add_guard_hook_groups(hooks, /*git_guard=*/true, /*kill_guard=*/true, project_dir_of(settings_path), repointed);
        }

        // --- PostToolUse: the failure nudge. Grep only, not
        // Glob — Glob's "pattern" is a file-glob wildcard, not a content
        // search term, so the "identifier-shaped, zero matches" framing
        // this fires on doesn't apply to it. `${tool_response}` and
        // `${tool_input.pattern}` both verified against Claude Code's own
        // hook docs (the same pass that confirmed PostToolUse
        // mcp_tool hooks support additionalContext at all — see
        // ToolsMemory.cpp's own comment on the envelope). Deliberately NO
        // `sessionId`: this entry is meant to re-arm on
        // every qualifying failure, not share the once-per-session gate
        // the PreToolUse entries above use.
        const nlohmann::json grep_failure_nudge_input = nlohmann::json{
            {"category", "search"},
            {"toolName", "${tool_name}"},
            {"pattern", "${tool_input.pattern}"},
            {"resultSummary", "${tool_response}"},
            {"hookOutput", true},
        };
        constexpr std::string_view kGrepOnlyMatcher = R"(^Grep$)";

        if (!hooks.contains("PostToolUse") || !hooks.at("PostToolUse").is_array())
        {
            hooks["PostToolUse"] = nlohmann::json::array();
        }
        if (!upsert_hook_input(hooks.at("PostToolUse"), "nudge", grep_failure_nudge_input, kGrepOnlyMatcher))
        {
            hooks.at("PostToolUse").push_back(nlohmann::json{
                {"matcher", std::string(kGrepOnlyMatcher)},
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "nudge"},
                    {"input", grep_failure_nudge_input},
                    {"timeout", 5},
                }})},
            });
        }

        // --- PostToolUse: index action=dirty (mark-dirty)
        // — the post-edit hook that fills CLAUDE.md's
        // long-standing "After editing files → gap" row. Every file the
        // agent edits gets one cheap idempotent dirty_path row; draining
        // is the server's job (a full directory index, or the
        // auto-repair heartbeat once enabled). Deliberately NO
        // hookOutput (the mark is silent bookkeeping, nothing to inject),
        // no sessionId (no throttle — every edit re-marks, which just
        // refreshes marked_at), and no repo/workspace scoping (the server
        // infers the owning repo from the tracked path — a static hook
        // input can't know which of a workspace's repos a given file
        // belongs to). `${tool_input.file_path}` covers Edit/Write;
        // NotebookEdit's field is notebook_path, so its calls arrive with
        // the literal template unsubstituted — the dirty handler treats a
        // "${"-prefixed path as an honest no-op (same degrade posture as
        // recall's ${prompt} guard).
        const nlohmann::json edit_dirty_input = nlohmann::json{
            {"action", "dirty"},
            {"path", "${tool_input.file_path}"},
        };
        constexpr std::string_view kEditMatcher = R"(^(Edit|Write|MultiEdit|NotebookEdit)$)";
        if (!upsert_hook_input(hooks.at("PostToolUse"), "index", edit_dirty_input, kEditMatcher))
        {
            hooks.at("PostToolUse").push_back(nlohmann::json{
                {"matcher", std::string(kEditMatcher)},
                {"hooks", nlohmann::json::array({nlohmann::json{
                    {"type", "mcp_tool"},
                    {"server", std::string(Brand::kMcpConfigKey)},
                    {"tool", "index"},
                    {"input", edit_dirty_input},
                    {"timeout", 5},
                }})},
            });
        }

        std::error_code dir_ec;
        std::filesystem::create_directories(std::filesystem::path(settings_path).parent_path(), dir_ec);

        std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            std::cerr << "kaarne-index --init --hooks: could not write " << settings_path << std::endl;
            return 1;
        }
        out << config.dump(2) << "\n";
        say_repointed_lines(settings_path, raw, repointed);
        std::string scope_note = " (no --workspace/--repo given — global scope only).";
        if (!repo_root.empty())
        {
            scope_note = " for \"" + repo_root + "\".";
        }
        else if (!workspace.empty())
        {
            scope_note = " for workspace \"" + workspace + "\".";
        }
        std::cout << "kaarne-index --init --hooks: " << settings_path << " now has the digest/capture/steering hook block" << scope_note
                   << std::endl;
        return 0;
    }

    std::expected<void, std::string> write_claude_guard_hooks(const std::string& settings_path, bool git_guard, bool kill_guard)
    {
        nlohmann::json config = nlohmann::json::object();
        std::string raw; // the file as read: say_repointed_lines finds the lines in it
        std::error_code exists_ec;
        if (std::filesystem::exists(settings_path, exists_ec) && !exists_ec)
        {
            std::ifstream in(settings_path, std::ios::binary);
            if (!in)
            {
                return std::unexpected(settings_path + " exists but could not be opened for reading");
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            raw = buffer.str();
            config = nlohmann::json::parse(raw, nullptr, false);
            if (config.is_discarded() || !config.is_object())
            {
                return std::unexpected(settings_path + " exists but is not a JSON object — not touching it, guard hooks NOT registered");
            }
        }
        if (!config.contains("hooks") || !config.at("hooks").is_object())
        {
            if (config.contains("hooks"))
            {
                return std::unexpected(settings_path + " has a non-object \"hooks\" value — not touching it, guard hooks NOT registered");
            }
            config["hooks"] = nlohmann::json::object();
        }
        if (config.at("hooks").contains("PreToolUse") && !config.at("hooks").at("PreToolUse").is_array())
        {
            return std::unexpected(settings_path + " has a non-array hooks.PreToolUse value — not touching it, guard hooks NOT registered");
        }
        std::vector<RepointedName> repointed;
        add_guard_hook_groups(config.at("hooks"), git_guard, kill_guard, project_dir_of(settings_path), repointed);

        std::error_code dir_ec;
        std::filesystem::create_directories(std::filesystem::path(settings_path).parent_path(), dir_ec);
        std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected("could not open " + settings_path + " for writing");
        }
        out << config.dump(2) << "\n";
        out.close();
        if (!out)
        {
            return std::unexpected("could not write " + settings_path);
        }
        say_repointed_lines(settings_path, raw, repointed);
        return {};
    }

    // See this function's own
    // header comment (KaarneInitHooks.hpp) for the WHY; this is the WHAT,
    // structurally a smaller sibling of write_claude_guard_hooks just
    // above (same load/validate/merge/write shape, one group instead of
    // up to two, no `git_guard`/`kill_guard` toggle since there is nothing
    // to condition this one on beyond the script itself being checked out
    // — the caller (Worktree.cpp's ensure_worktree_guard_hooks-adjacent
    // registration) already skips calling this at all when
    // packaging/hooks/kaarne-report-denial.sh isn't present in this
    // worktree, the same honest-skip the guard hooks use for their own
    // scripts).
    std::expected<void, std::string> write_claude_denial_hook(const std::string& settings_path)
    {
        nlohmann::json config = nlohmann::json::object();
        std::string raw; // the file as read: say_repointed_lines finds the lines in it
        std::error_code exists_ec;
        if (std::filesystem::exists(settings_path, exists_ec) && !exists_ec)
        {
            std::ifstream in(settings_path, std::ios::binary);
            if (!in)
            {
                return std::unexpected(settings_path + " exists but could not be opened for reading");
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            raw = buffer.str();
            config = nlohmann::json::parse(raw, nullptr, false);
            if (config.is_discarded() || !config.is_object())
            {
                return std::unexpected(settings_path + " exists but is not a JSON object — not touching it, denial hook NOT registered");
            }
        }
        if (!config.contains("hooks") || !config.at("hooks").is_object())
        {
            if (config.contains("hooks"))
            {
                return std::unexpected(settings_path + " has a non-object \"hooks\" value — not touching it, denial hook NOT registered");
            }
            config["hooks"] = nlohmann::json::object();
        }
        auto& hooks = config.at("hooks");
        if (hooks.contains("PermissionDenied") && !hooks.at("PermissionDenied").is_array())
        {
            return std::unexpected(settings_path + " has a non-array hooks.PermissionDenied value — not touching it, denial hook NOT registered");
        }
        if (!hooks.contains("PermissionDenied") || !hooks.at("PermissionDenied").is_array())
        {
            hooks["PermissionDenied"] = nlohmann::json::array();
        }
        auto& permission_denied = hooks.at("PermissionDenied");
        // No matcher — every denied tool call is worth an audit row, not
        // just Bash/PowerShell (the two guards above narrow to what THEY
        // enforce; this one only ever observes what Claude Code's own
        // classifier already decided). An other-brand entry is re-pointed.
        std::vector<RepointedName> repointed;
        ensure_command_hook(permission_denied, "", kDenialScript, project_dir_of(settings_path), 10, repointed);

        std::error_code dir_ec;
        std::filesystem::create_directories(std::filesystem::path(settings_path).parent_path(), dir_ec);
        std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected("could not open " + settings_path + " for writing");
        }
        out << config.dump(2) << "\n";
        out.close();
        if (!out)
        {
            return std::unexpected("could not write " + settings_path);
        }
        say_repointed_lines(settings_path, raw, repointed);
        return {};
    }
} // namespace kaarne
