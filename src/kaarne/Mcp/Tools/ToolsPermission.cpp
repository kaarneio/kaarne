// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsPermission.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Json.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Storage/AgentPermissionRequestStore.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <thread>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // Matches the polling cadence already established elsewhere in
        // this codebase for "wait on another process/thread to finish a
        // job" (KaarneIndexRemote.cpp, ApiRoutes.cpp's own job-status
        // loop) — fast enough that a human answering feels instant, slow
        // enough not to hammer a shared sqlite file with a query every
        // few milliseconds for however long a human takes to click.
        constexpr auto kPollInterval = std::chrono::milliseconds(200);

        [[nodiscard]] nlohmann::json deny_result(std::string_view message)
        {
            return tool_result(nlohmann::json{{"behavior", "deny"}, {"message", std::string(message)}}.dump());
        }

        std::expected<nlohmann::json, Error> handle_permission_prompt_tool(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext&)
        {
            // No orchestrator session means no dashboard anywhere could
            // ever surface this to a human — an ordinary interactively-run
            // kaarned (this very session included) has no
            // KAARNE_AGENT_SESSION_ID at all. Deny rather than create a
            // 'pending' row nothing will ever poll-answer, which would
            // just hang the calling `claude -p` turn forever for no
            // reason a human could discover.
            if (!deps.own_agent_session_id || deps.own_agent_session_id->empty())
            {
                return deny_result(
                    "Kaarne: no orchestrator session — this Kaarne MCP server wasn't launched by the orchestrator, so there is no dashboard to ask.");
            }

            auto tool_name = invalid_params(require_field<std::string>(arguments, "tool_name"), "permission_prompt requires a string `tool_name`");
            if (!tool_name)
            {
                return std::unexpected(std::move(tool_name).error());
            }
            const std::string tool_use_id = optional_field<std::string>(arguments, "tool_use_id", std::string{}).value_or(std::string{});
            const nlohmann::json input = arguments.contains("input") ? arguments.at("input") : nlohmann::json::object();

            // Routed through the
            // WriteQueue — mechanical shape change, same behavior.
            // `input_json` materialized into a named local first so the
            // lambda's by-reference capture binds a real, named lifetime
            // rather than the input.dump() call-argument temporary.
            //
            // This call runs BEFORE the polling loop below ever gets a
            // chance to release the lock — result needed (request_id
            // feeds the poll below and the eventual response), so this
            // stays a real .get() wait. Same safe-minimum fix as the loop
            // below's own UnlockForSlowIo use (this file's pre-existing
            // one): release dispatch_mutex_ around JUST
            // this wait.
            const std::string input_json = input.dump();
            std::expected<std::string, Error> request_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                request_id = deps.write_queue
                                 .submit([&deps, &tool_name, &input_json, &tool_use_id](Storage::Database& db) {
                                     return Storage::create_permission_request(
                                         db, *deps.own_agent_session_id, *tool_name, input_json, tool_use_id);
                                 })
                                 .get();
            }
            if (!request_id)
            {
                return std::unexpected(make_internal_error("permission_prompt: " + request_id.error().message));
            }

            // No timeout — match the
            // CLI's own real behavior of waiting indefinitely for a human,
            // rather than inventing a Kaarne-side auto-deny policy the CLI
            // itself has no concept of.
            //
            // This does not
            // hold Server's own dispatch_mutex_ for the ENTIRE wait:
            // dispatch_mutex_ isn't scoped to one connection, it's
            // process-global (every /api/* route and the SSE drain loop
            // too, not just sibling tool calls on this same stdio pipe) —
            // so a human taking even a few seconds to click Allow/Deny
            // would stall the WHOLE dashboard for this nested process, not
            // just a sibling tool call. The pattern used throughout:
            // read under the lock,
            // release for the wait, reacquire for the next read. Safe to
            // release here specifically because nothing about this loop
            // depends on serialization against other dispatch_mutex_
            // holders — each iteration re-reads the row FRESH by
            // `request_id` (never holds a pointer/reference across the
            // unlock), and the row this poll is waiting on is written by
            // a COMPLETELY different route (the dashboard's own answer
            // endpoint) that needs this same lock to run at all — holding
            // it the whole time would make that
            // answer impossible to ever actually process for this
            // process's own dashboard-facing routes, and would not protect
            // anything.
            while (true)
            {
                auto row = Storage::get_permission_request(deps.db, *request_id);
                if (!row)
                {
                    return std::unexpected(make_internal_error("permission_prompt: " + row.error().message));
                }
                if (!row->has_value())
                {
                    return std::unexpected(make_internal_error("permission_prompt: request " + *request_id + " vanished mid-poll"));
                }
                if ((*row)->status == "allow")
                {
                    // A human may have
                    // edited the input before allowing it. Claude Code runs
                    // the tool with whatever updatedInput says (and is not
                    // told it changed), so an edit is returned verbatim and
                    // an unedited allow still returns the original. A stored
                    // edit that cannot be parsed is DENIED, never replaced by
                    // the original the human edited away.
                    if (!(*row)->updated_input)
                    {
                        return tool_result(nlohmann::json{{"behavior", "allow"}, {"updatedInput", input}}.dump());
                    }
                    auto edited = nlohmann::json::parse(*(*row)->updated_input, nullptr, false);
                    if (edited.is_discarded() || !edited.is_object())
                    {
                        return deny_result("Kaarne: the approved (edited) input for this tool call could not be read back, so it was denied "
                                           "rather than run as originally requested.");
                    }
                    return tool_result(nlohmann::json{{"behavior", "allow"}, {"updatedInput", std::move(edited)}}.dump());
                }
                if ((*row)->status == "deny")
                {
                    return deny_result((*row)->message.value_or("Denied."));
                }
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    std::this_thread::sleep_for(kPollInterval);
                }
            }
        }
    } // namespace

    void register_permission_tools(std::vector<Server::Tool>& tools)
    {
        // Tool::description is a string_view: the expanded text has to outlive the registry.
        static const std::string permission_prompt_description = expand_mcp_tool_prefix(
            "NOT for agents to call directly — this is the target of a spawned session's own "
            "--permission-prompt-tool {{mcp_tool_prefix}}permission_prompt flag; Claude Code's `-p` CLI calls it "
            "automatically when a tool call needs approval under a non-bypassing permission mode. Writes a "
            "pending-approval row keyed by this Kaarne process's own orchestrator session id "
            "(KAARNE_AGENT_SESSION_ID), then blocks polling that row until the dashboard answers it (no "
            "timeout — matches the CLI's own indefinite wait for a human) or denies immediately if this "
            "process has no orchestrator session to ask at all.");
        tools.push_back(Server::Tool{
            .name = "permission_prompt",
            .description = permission_prompt_description,
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"tool_name", nlohmann::json{{"type", "string"}}},
                    {"input", nlohmann::json{{"type", "object"}}},
                    {"tool_use_id", nlohmann::json{{"type", "string"}}},
                }},
                {"required", nlohmann::json::array({"tool_name"})},
            },
            .handler = handle_permission_prompt_tool,
            .min_role = std::nullopt, // authenticated is enough — same reading ping/parse got: it touches no data outside its own caller's own session-scoped approval queue.
        });
    }
} // namespace kaarne::Mcp::Tools
