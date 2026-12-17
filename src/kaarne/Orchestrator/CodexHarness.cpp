// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CodexHarness.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Orchestrator/CodexModels.hpp" // codex_cli_version_from_user_agent
#include "kaarne/TextUtils.hpp"                  // truncate_utf8_safe

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace kaarne::Orchestrator
{
    using Json = nlohmann::json;

    namespace
    {
        constexpr std::string_view kCodexReasoningEfforts[] = {"minimal", "low", "medium", "high"};
    }

    std::optional<std::string> codex_reasoning_effort(std::string_view kaarne_effort, const std::vector<std::string>* advertised)
    {
        if (advertised != nullptr && !advertised->empty())
        {
            // The accepted set is EXACTLY what the model advertises, passed verbatim.
            for (const auto& level : *advertised)
                if (kaarne_effort == level)
                    return level;
            return std::nullopt;
        }
        for (const auto level : kCodexReasoningEfforts)
            if (kaarne_effort == level)
                return std::string(level);
        return std::nullopt;
    }

    std::string codex_reasoning_effort_levels(const std::vector<std::string>* advertised)
    {
        std::string out;
        if (advertised != nullptr && !advertised->empty())
        {
            for (const auto& level : *advertised)
                out += (out.empty() ? "" : ", ") + level;
            return out;
        }
        for (const auto level : kCodexReasoningEfforts)
            out += (out.empty() ? "" : ", ") + std::string(level);
        return out;
    }

    namespace
    {
        // How much of a declined server request's params rides on the
        // RequestRejected event (CodexEvent::message). Unredacted here; the
        // session adapter redacts before anything is surfaced.
        constexpr std::size_t kRequestExcerptBytes = 1024;
        constexpr std::size_t kMcpErrorBytes = 500;
        constexpr std::size_t kMaxPendingApprovals = 64;

        // Defensive reads -- a field of an unexpected shape is
        // skipped, never an exception (an exception here would fail the whole
        // session as "malformed frame" over an observability field).
        [[nodiscard]] std::string bounded_string(const Json& value, std::size_t max_bytes = kMaxStartFactBytes)
        {
            return value.is_string() ? kaarne::truncate_utf8_safe(value.get_ref<const std::string&>(), max_bytes) : std::string{};
        }

        [[nodiscard]] CodexStartFacts read_start_facts(const Json& result)
        {
            CodexStartFacts facts;
            if (const auto sources = result.find("instructionSources"); sources != result.end() && sources->is_array())
            {
                for (const auto& entry : *sources)
                {
                    if (facts.instruction_sources.size() >= kMaxInstructionSources)
                        break;
                    if (entry.is_string())
                        facts.instruction_sources.push_back(bounded_string(entry));
                }
            }
            // AskForApproval: "untrusted"|"on-request"|"never" or {granular:{...}}.
            if (const auto policy = result.find("approvalPolicy"); policy != result.end())
            {
                if (policy->is_string())
                    facts.approval_policy = bounded_string(*policy);
                else if (policy->is_object() && policy->size() == 1)
                    facts.approval_policy = bounded_string(Json(policy->begin().key()));
            }
            // SandboxPolicy: {type:"dangerFullAccess"|"readOnly"|"externalSandbox"|"workspaceWrite", ...}.
            if (const auto sandbox = result.find("sandbox"); sandbox != result.end())
            {
                if (sandbox->is_string())
                    facts.sandbox = bounded_string(*sandbox);
                else if (sandbox->is_object())
                    if (const auto type = sandbox->find("type"); type != sandbox->end())
                        facts.sandbox = bounded_string(*type);
            }
            return facts;
        }

        // ---- per-method capture and answer schemas ----

        constexpr std::string_view kCommandApproval = "item/commandExecution/requestApproval";
        constexpr std::string_view kFileChangeApproval = "item/fileChange/requestApproval";
        constexpr std::string_view kPermissionsApproval = "item/permissions/requestApproval";
        constexpr std::string_view kToolUserInput = "item/tool/requestUserInput";
        constexpr std::string_view kMcpElicitation = "mcpServer/elicitation/request";

        [[nodiscard]] bool is_string_member(const Json& object, std::string_view key)
        {
            const auto found = object.find(key);
            return found != object.end() && found->is_string();
        }

        // The JSON-RPC `result` that answers `method` with "no": what the
        // core writes when the turn ends or is interrupted before a human
        // decided. Each is schema-valid for its method (codex-cli 0.160).
        [[nodiscard]] Json decline_result(std::string_view method)
        {
            if (method == kPermissionsApproval)
                return Json{{"permissions", Json::object()}, {"scope", "turn"}}; // nothing granted
            if (method == kMcpElicitation)
                return Json{{"action", "decline"}, {"content", nullptr}, {"_meta", nullptr}};
            if (method == kToolUserInput)
                return Json{{"answers", Json::object()}}; // no answer to any question
            return Json{{"decision", "decline"}};
        }

        // What a captured request remembers for validating its answer:
        //   permissions -> the requested RequestPermissionProfile;
        //   user input  -> {"ids": [question ids]};
        //   elicitation -> {"mode": ..., "properties": [names] (form mode only)}.
        // nullopt = not a shape Kaarne can answer: the visible -32601 refusal.
        [[nodiscard]] std::optional<Json> capture_shape(std::string_view method, const Json& params)
        {
            if (method == kCommandApproval || method == kFileChangeApproval)
                return Json(nullptr);
            if (method == kPermissionsApproval)
            {
                const auto permissions = params.find("permissions");
                if (permissions == params.end() || !permissions->is_object())
                    return std::nullopt;
                return *permissions;
            }
            if (method == kToolUserInput)
            {
                const auto questions = params.find("questions");
                if (questions == params.end() || !questions->is_array() || questions->empty())
                    return std::nullopt;
                Json ids = Json::array();
                for (const auto& question : *questions)
                {
                    if (!question.is_object() || !is_string_member(question, "id"))
                        return std::nullopt;
                    ids.push_back(question.at("id"));
                }
                return Json{{"ids", std::move(ids)}};
            }
            if (method == kMcpElicitation)
            {
                if (!is_string_member(params, "mode") || !is_string_member(params, "message"))
                    return std::nullopt;
                const auto& mode = params.at("mode").get_ref<const std::string&>();
                Json shape{{"mode", mode}};
                if (mode == "form")
                {
                    const auto schema = params.find("requestedSchema");
                    if (schema == params.end() || !schema->is_object())
                        return std::nullopt;
                    const auto properties = schema->find("properties");
                    if (properties == schema->end() || !properties->is_object())
                        return std::nullopt;
                    Json names = Json::array();
                    for (const auto& item : properties->items())
                        names.push_back(item.key());
                    shape["properties"] = std::move(names);
                }
                else if (mode == "openai/form" || mode == "openaiForm")
                {
                    if (!params.contains("requestedSchema"))
                        return std::nullopt;
                }
                else if (mode == "url")
                {
                    if (!is_string_member(params, "url") || !is_string_member(params, "elicitationId"))
                        return std::nullopt;
                }
                else
                    return std::nullopt;
                return shape;
            }
            return std::nullopt;
        }

        [[nodiscard]] bool contains_value(const Json& array, const Json& value)
        {
            return array.is_array() && std::find(array.begin(), array.end(), value) != array.end();
        }

        // Granted must be a subset of requested (GrantedPermissionProfile {network?, fileSystem?}).
        [[nodiscard]] std::expected<void, std::string> check_permission_grant(const Json& requested, const Json& granted)
        {
            if (!granted.is_object())
                return std::unexpected("permissions must be an object");
            for (const auto& item : granted.items())
            {
                if (item.key() == "network")
                {
                    const auto asked = requested.find("network");
                    const bool network_requested = asked != requested.end() && asked->is_object() && asked->contains("enabled") &&
                        asked->at("enabled") == Json(true);
                    if (item.value() != Json{{"enabled", true}} || !network_requested)
                        return std::unexpected("network access was not requested, or the grant is not {enabled:true}");
                }
                else if (item.key() == "fileSystem")
                {
                    const auto asked = requested.find("fileSystem");
                    if (asked == requested.end() || !asked->is_object() || !item.value().is_object())
                        return std::unexpected("file-system access was not requested");
                    for (const auto& part : item.value().items())
                    {
                        const auto& key = part.key();
                        if (key != "read" && key != "write" && key != "entries")
                            return std::unexpected("unknown file-system grant field");
                        if (part.value().is_null() && key != "entries")
                            continue;
                        if (!part.value().is_array())
                            return std::unexpected("file-system grant fields are arrays");
                        const auto asked_part = asked->find(key);
                        for (const auto& value : part.value())
                        {
                            if (asked_part == asked->end() || !contains_value(*asked_part, value))
                                return std::unexpected("a granted file-system " + key + " entry was not requested");
                        }
                    }
                }
                else
                    return std::unexpected("unknown permission field");
            }
            return {};
        }

        // Validates `result` against the schema of the request it answers.
        [[nodiscard]] std::expected<void, std::string> check_result(std::string_view method, const Json& shape, const Json& result)
        {
            if (!result.is_object())
                return std::unexpected("the result must be an object");
            if (method == kCommandApproval || method == kFileChangeApproval)
            {
                const auto decision = result.find("decision");
                if (result.size() != 1 || decision == result.end() || !decision->is_string())
                    return std::unexpected("Unsupported Codex approval decision");
                const auto& text = decision->get_ref<const std::string&>();
                if (text != "accept" && text != "acceptForSession" && text != "decline" && text != "cancel")
                    return std::unexpected("Unsupported Codex approval decision");
                return {};
            }
            if (method == kPermissionsApproval)
            {
                const auto scope = result.find("scope");
                if (result.size() != 2 || !result.contains("permissions") || scope == result.end() ||
                    (*scope != Json("turn") && *scope != Json("session")))
                    return std::unexpected("a permissions answer is {permissions, scope: turn|session}");
                return check_permission_grant(shape, result.at("permissions"));
            }
            if (method == kMcpElicitation)
            {
                const auto action = result.find("action");
                if (result.size() != 3 || action == result.end() || !result.contains("content") || !result.contains("_meta") ||
                    !result.at("_meta").is_null())
                    return std::unexpected("an elicitation answer is {action, content, _meta: null}");
                if (*action != Json("accept") && *action != Json("decline") && *action != Json("cancel"))
                    return std::unexpected("Unsupported elicitation action");
                const auto& content = result.at("content");
                if (*action != Json("accept") || shape.value("mode", std::string{}) == "url")
                {
                    if (!content.is_null())
                        return std::unexpected("content is only sent with accept (and never for a url elicitation)");
                    return {};
                }
                if (!content.is_object())
                    return std::unexpected("accepted elicitation content must be an object");
                if (shape.value("mode", std::string{}) == "form")
                {
                    for (const auto& item : content.items())
                    {
                        if (!contains_value(shape.at("properties"), Json(item.key())))
                            return std::unexpected("content names a field the requested schema does not");
                    }
                }
                return {};
            }
            if (method == kToolUserInput)
            {
                const auto answers = result.find("answers");
                if (result.size() != 1 || answers == result.end() || !answers->is_object())
                    return std::unexpected("a user-input answer is {answers: {<question id>: {answers: [..]}}}");
                for (const auto& item : answers->items())
                {
                    if (!contains_value(shape.at("ids"), Json(item.key())))
                        return std::unexpected("an answer names a question that was not asked");
                    const auto& answer = item.value();
                    if (!answer.is_object() || answer.size() != 1 || !answer.contains("answers") || !answer.at("answers").is_array())
                        return std::unexpected("each answer is {answers: [string...]}");
                    for (const auto& text : answer.at("answers"))
                    {
                        if (!text.is_string())
                            return std::unexpected("each answer is {answers: [string...]}");
                    }
                }
                return {};
            }
            return std::unexpected("Kaarne cannot answer this Codex request");
        }
    } // namespace

    struct CodexHarness::Impl
    {
        enum class State
        {
            Created,
            Initializing,
            OpeningThread,
            Idle,
            Turning,
            Failed
        };
        enum class Request
        {
            Initialize,
            Thread,
            Turn,
            Interrupt,
            McpList
        };

        CodexThreadOptions options;
        std::size_t max_frame_bytes;
        State state = State::Created;
        std::uint64_t next_id = 1;
        std::map<std::string, Request> pending;
        struct ApprovalRequest
        {
            Json id;
            std::string method;
            std::string turn_id;
            Json shape; // What the answer is validated against (capture_shape)
        };
        std::map<std::string, ApprovalRequest> approvals;
        std::string buffer;
        std::string thread;
        std::string turn;
        std::string completed_turn;
        std::string cli_version; // Parsed from the initialize result's userAgent
        CodexStartFacts start_facts;   // From the thread/start|resume response
        CodexMcpObservation kaarne_mcp; // startupStatus notifications / mcpServerStatus/list
        bool turn_finished = false;
        bool turn_started = false;

        std::string request(Request kind, std::string_view method, Json params)
        {
            // String IDs avoid integer-width changes through intermediate clients.
            const auto id = "kaarne-codex-" + std::to_string(next_id++);
            pending.emplace(id, kind);
            return Json{{"id", id}, {"method", method}, {"params", std::move(params)}}.dump() + "\n";
        }

        bool has_pending(Request kind) const
        {
            for (const auto& [id, request_kind] : pending)
            {
                (void)id;
                if (request_kind == kind)
                    return true;
            }
            return false;
        }

        void fail(CodexOutput& output, std::string_view reason)
        {
            if (state == State::Failed)
                return;
            state = State::Failed;
            pending.clear();
            approvals.clear();
            buffer.clear();
            output.writes.clear();
            output.events.push_back({CodexEventKind::Error, {}, {}, std::string(reason)});
        }

        void finish_if_settled()
        {
            // Completion can precede the turn/start response or interrupt ACK.
            // Do not dispatch the next mailbox entry until both are reconciled.
            if (state == State::Turning && turn_finished && !has_pending(Request::Turn) &&
                !has_pending(Request::Interrupt))
            {
                state = State::Idle;
                completed_turn = turn;
                turn.clear();
            }
        }

        // The app-server's Turn.error is a TurnError object
        // {message, codexErrorInfo, additionalDetails}; tolerate a bare string
        // or any other shape (kept verbatim as JSON text) so a provider
        // message is never lost to a shape this core does not know.
        static std::string turn_error_text(const Json& turn_value)
        {
            if (!turn_value.contains("error") || turn_value.at("error").is_null())
                return {};
            const auto& error = turn_value.at("error");
            if (error.is_string())
                return error.get<std::string>();
            if (error.is_object() && error.contains("message") && error.at("message").is_string())
                return error.at("message").get<std::string>();
            return error.dump(-1, ' ', false, Json::error_handler_t::replace);
        }

        void observe_turn(const Json& value, const Json& frame, CodexOutput& output)
        {
            const auto id = value.at("id").get<std::string>();
            const auto status = value.at("status").get<std::string>();
            if (id.empty())
                throw std::runtime_error("empty turn id");
            if (id == completed_turn)
                return; // late duplicate notification
            if (state != State::Turning || (!turn.empty() && turn != id))
            {
                // Codex starts turns of its own (the
                // /goal engine continues an active thread goal ~20 ms after a
                // turn ends). Such a turn is adopted -- followed like any turn,
                // with no turn_replies entry since Kaarne never asked -- when
                // nothing of Kaarne's is open: the core is Idle, or the previous
                // turn already finished and only its interrupt ACK is
                // outstanding (no turn/start answer pending). A different id
                // while a turn/start answer is pending, or while the open turn
                // is still running, stays a protocol failure.
                const bool idle = state == State::Idle;
                const bool previous_finished = state == State::Turning && !turn.empty() && turn_finished && !has_pending(Request::Turn);
                if (status == "inProgress" && (idle || previous_finished))
                {
                    if (!turn.empty())
                        completed_turn = turn; // a late duplicate of the finished turn is ignored
                    state = State::Turning;
                    turn = id;
                    turn_finished = false;
                    turn_started = true;
                    output.events.push_back({CodexEventKind::TurnStarted, "turn/started", frame.dump(), "server_initiated"});
                    return;
                }
                const auto bounded = [](std::string_view text) { return kaarne::truncate_utf8_safe(text, 120); };
                fail(output, "Unexpected Codex turn identity (got " + bounded(id) + " status " + bounded(status) +
                                 ", open turn " + (turn.empty() ? std::string(state == State::Turning ? "not yet named" : "none") : bounded(turn)) +
                                 (has_pending(Request::Turn) ? ", turn/start answer pending)" : ")"));
                return;
            }
            turn = id;
            if (status == "inProgress")
            {
                if (!turn_started && !turn_finished)
                {
                    turn_started = true;
                    output.events.push_back({CodexEventKind::TurnStarted, "turn/started", frame.dump(), {}});
                }
            }
            else if (status == "completed" || status == "failed" || status == "interrupted")
            {
                if (!turn_finished)
                {
                    turn_finished = true;
                    // A UI decision after this turn ends must never reach a
                    // later turn. Resolve the still-live callbacks as denied.
                    for (const auto& [key, request] : approvals)
                    {
                        (void)key;
                        output.writes.push_back(
                            Json{{"id", request.id}, {"result", decline_result(request.method)}}.dump() + "\n");
                    }
                    approvals.clear();
                    CodexEvent completed{CodexEventKind::TurnCompleted, "turn/completed", frame.dump(), status, {}};
                    if (status == "failed")
                        completed.error = turn_error_text(value);
                    output.events.push_back(std::move(completed));
                }
                finish_if_settled();
            }
            else
            {
                fail(output, "Unknown Codex turn status");
            }
        }

        Json thread_params() const
        {
            Json params{
                {"cwd", options.cwd}, {"sandbox", options.sandbox}, {"approvalPolicy", options.approval_policy}};
            if (options.resume_thread_id)
            {
                params["threadId"] = *options.resume_thread_id;
                // The saved thread remains the source of history; Kaarne
                // displays its own persisted transcript. Do not hydrate old
                // turns into this bounded JSON-RPC stream during resume.
                params["excludeTurns"] = true;
            }
            if (options.model)
                params["model"] = *options.model;
            if (options.base_instructions)
                params["baseInstructions"] = *options.base_instructions;
            if (options.developer_instructions)
                params["developerInstructions"] = *options.developer_instructions;
            return params;
        }

        void response(const Json& frame, CodexOutput& output)
        {
            const auto id = frame.at("id").get<std::string>();
            const auto found = pending.find(id);
            if (found == pending.end())
            {
                fail(output, "Unmatched Codex response id");
                return;
            }
            const auto kind = found->second;
            pending.erase(found);
            if (frame.contains("error") == frame.contains("result"))
            {
                fail(output, "Codex response must contain exactly one result or error");
                return;
            }
            if (kind == Request::McpList)
            {
                // Strictly best-effort -- an error answer, or an
                // answer of a shape this core does not know, leaves the
                // observation unchanged and never fails the core.
                if (frame.contains("result"))
                    observe_mcp_list(frame.at("result"));
                return;
            }
            if (frame.contains("error"))
            {
                // A rejected start is safe to retry only before any turn activity.
                // Interrupt errors leave the existing turn running.
                if (kind == Request::Interrupt || (kind == Request::Turn && turn.empty()))
                {
                    output.events.push_back({CodexEventKind::Error, {}, frame.dump(), "Codex request rejected"});
                    if (kind == Request::Turn)
                    {
                        state = State::Idle;
                        output.turn_replies.push_back({id, false, {}});
                    }
                    else
                    {
                        output.interrupt_replies.push_back({id, false});
                    }
                    finish_if_settled();
                }
                else
                    fail(output, "Codex startup or active turn request failed");
                return;
            }
            const auto& result = frame.at("result");
            if (!result.is_object())
                throw std::runtime_error("result is not an object");
            switch (kind)
            {
            case Request::Initialize:
                if (const auto agent = result.find("userAgent"); agent != result.end() && agent->is_string())
                    cli_version = codex_cli_version_from_user_agent(agent->get<std::string>()).value_or(std::string{});
                output.writes.push_back(Json{{"method", "initialized"}}.dump() + "\n");
                output.writes.push_back(request(
                    Request::Thread, options.resume_thread_id ? "thread/resume" : "thread/start", thread_params()));
                state = State::OpeningThread;
                break;
            case Request::Thread:
                thread = result.at("thread").at("id").get<std::string>();
                if (thread.empty() || (options.resume_thread_id && thread != *options.resume_thread_id))
                {
                    fail(output, "Codex returned an unexpected thread identity");
                    break;
                }
                state = State::Idle;
                start_facts = read_start_facts(result);
                output.events.push_back({CodexEventKind::Ready, {}, frame.dump(), {}});
                if (options.request_mcp_status)
                {
                    output.writes.push_back(request(
                        Request::McpList, "mcpServerStatus/list",
                        {{"threadId", thread},
                         {"serverName", std::string(kKaarneMcpServerName)},
                         {"detail", "toolsAndAuthOnly"},
                         {"limit", 8}}));
                }
                break;
            case Request::Turn:
                observe_turn(result.at("turn"), frame, output);
                if (state != State::Failed)
                    output.turn_replies.push_back({id, true, result.at("turn").at("id").get<std::string>()});
                finish_if_settled();
                break;
            case Request::Interrupt:
                output.interrupt_replies.push_back({id, true});
                finish_if_settled(); // the ACK alone does not finish a turn
                break;
            case Request::McpList:
                break; // answered above
            }
        }

        // `mcpServer/startupStatus/updated` {name, status, error?, threadId?}.
        void observe_mcp_startup(const Json& frame)
        {
            const auto params = frame.find("params");
            if (params == frame.end() || !params->is_object())
                return;
            const auto name = params->find("name");
            const auto status = params->find("status");
            if (name == params->end() || !name->is_string() || !is_mcp_config_key(name->get_ref<const std::string&>()) ||
                status == params->end() || !status->is_string())
                return;
            if (const auto owner = params->find("threadId");
                owner != params->end() && owner->is_string() && !thread.empty() && owner->get_ref<const std::string&>() != thread)
                return; // another thread's server
            const auto& text = status->get_ref<const std::string&>();
            if (text != "starting" && text != "ready" && text != "failed" && text != "cancelled")
                return;
            kaarne_mcp.status = text;
            kaarne_mcp.absent = false;
            kaarne_mcp.error.clear();
            if (const auto error = params->find("error"); error != params->end())
                kaarne_mcp.error = bounded_string(*error, kMcpErrorBytes);
        }

        void observe_request_resolved(const Json& frame)
        {
            const auto params = frame.find("params");
            if (params == frame.end() || !params->is_object())
                return;
            const auto owner = params->find("threadId");
            const auto id = params->find("requestId");
            if (owner == params->end() || !owner->is_string() || owner->get_ref<const std::string&>() != thread ||
                id == params->end() || (!id->is_string() && !id->is_number_integer()))
                return;
            approvals.erase(id->dump());
        }

        // ListMcpServerStatusResponse {data:[McpServerStatus{name, runtimeStatus}], nextCursor}.
        void observe_mcp_list(const Json& result)
        {
            if (!result.is_object())
                return;
            const auto data = result.find("data");
            if (data == result.end() || !data->is_array())
                return;
            kaarne_mcp.listed = true;
            for (const auto& server : *data)
            {
                if (!server.is_object())
                    continue;
                const auto name = server.find("name");
                if (name == server.end() || !name->is_string() || !is_mcp_config_key(name->get_ref<const std::string&>()))
                    continue;
                kaarne_mcp.absent = false;
                if (!kaarne_mcp.status)
                {
                    // runtimeStatus is the thread runtime's connection state
                    // (null = unavailable), normalised to the notification vocabulary.
                    const auto runtime = server.find("runtimeStatus");
                    const auto text = runtime != server.end() ? bounded_string(*runtime, 40) : std::string{};
                    if (text == "connected")
                        kaarne_mcp.status = "ready";
                    else if (!text.empty())
                        kaarne_mcp.status = text;
                }
                return;
            }
            // Asked for `kaarne` alone: an empty last page = not loaded at all.
            kaarne_mcp.absent =
                !kaarne_mcp.status && data->empty() && (!result.contains("nextCursor") || result.at("nextCursor").is_null());
        }

        void line(std::string_view text, CodexOutput& output)
        {
            try
            {
                const auto frame = Json::parse(text);
                if (!frame.is_object())
                    throw std::runtime_error("frame is not an object");
                if (!frame.contains("method"))
                {
                    response(frame, output);
                    return;
                }
                const auto method = frame.at("method").get<std::string>();
                if (frame.contains("id"))
                {
                    const auto& id = frame.at("id");
                    if (!id.is_string() && !id.is_number_integer())
                        throw std::runtime_error("invalid request id");
                    // Never capture once the
                    // turn finished. State stays Turning until the turn/start
                    // reply or interrupt ACK settles it, and a request captured
                    // in that window would miss the completion decline below and
                    // could be answered during the NEXT turn before its id is known.
                    // permissions and MCP elicitation too, and
                    // tool user input when its own flag is set. A request of a
                    // shape Kaarne cannot answer (capture_shape) is refused below.
                    const bool capturable_method = method == kCommandApproval || method == kFileChangeApproval ||
                        method == kPermissionsApproval || method == kMcpElicitation ||
                        (method == kToolUserInput && options.capture_user_input_requests);
                    if (options.capture_approval_requests && capturable_method && state == State::Turning && !turn_finished)
                    {
                        const auto params = frame.find("params");
                        if (params != frame.end() && params->is_object() && params->contains("threadId") &&
                            params->at("threadId").is_string() && params->at("threadId").get_ref<const std::string&>() == thread)
                        {
                            const auto requested_turn = params->contains("turnId") && params->at("turnId").is_string()
                                ? params->at("turnId").get<std::string>() : std::string{};
                            // MCP elicitation's turnId is nullable (the app-server
                            // correlates it when it can): null means the open turn.
                            const bool turn_matches = !requested_turn.empty()
                                ? (turn.empty() || turn == requested_turn)
                                : method == kMcpElicitation && (!params->contains("turnId") || params->at("turnId").is_null());
                            auto shape = turn_matches ? capture_shape(method, *params) : std::nullopt;
                            if (shape && approvals.size() < kMaxPendingApprovals && !approvals.contains(id.dump()))
                            {
                                approvals.emplace(id.dump(), ApprovalRequest{id, method, requested_turn.empty() ? turn : requested_turn,
                                                                             std::move(*shape)});
                                output.events.push_back({CodexEventKind::ApprovalRequested, method, frame.dump(), {}});
                                return;
                            }
                        }
                    }
                    // Without a UI consumer, and for unsupported or stale
                    // requests, fail visibly and answer the app-server now.
                    output.writes.push_back(
                        Json{
                            {"id", id},
                            {"error",
                             {{"code", -32601},
                              {"message", "Kaarne cannot answer this Codex request (unsupported method, not the open turn of "
                                          "this thread, or a shape Kaarne cannot read)"}}}}
                            .dump() +
                        "\n");
                    // The event carries a bounded excerpt of the
                    // request's params (never the whole frame twice over) so the
                    // session adapter can say what was declined and for which
                    // MCP server/tool. The adapter redacts before it surfaces it.
                    std::string excerpt;
                    if (const auto params = frame.find("params"); params != frame.end())
                        excerpt = kaarne::truncate_utf8_safe(
                            params->dump(-1, ' ', false, Json::error_handler_t::replace), kRequestExcerptBytes);
                    output.events.push_back({CodexEventKind::RequestRejected, method, frame.dump(), std::move(excerpt)});
                    return;
                }
                if (method == "turn/started" || method == "turn/completed")
                {
                    const auto& params = frame.at("params");
                    if (params.at("threadId").get<std::string>() != thread)
                    {
                        fail(output, "Codex notification belongs to another thread");
                        return;
                    }
                    const auto status = params.at("turn").at("status").get<std::string>();
                    if ((method == "turn/started") != (status == "inProgress"))
                    {
                        fail(output, "Codex turn notification has an inconsistent status");
                        return;
                    }
                    observe_turn(params.at("turn"), frame, output);
                }
                else
                {
                    if (method == "mcpServer/startupStatus/updated")
                        observe_mcp_startup(frame);
                    // The app-server resolved a
                    // pending server request on its own (codex-cli 0.160
                    // ServerRequestResolvedNotification {threadId, requestId}),
                    // e.g. when it cleared a turn. A later human decision for it
                    // must be refused, never written.
                    if (method == "serverRequest/resolved")
                        observe_request_resolved(frame);
                    output.events.push_back({CodexEventKind::Notification, method, frame.dump(), {}});
                }
            }
            catch (const std::exception&)
            {
                // Parser exception text can contain prompt/credential fragments.
                fail(output, "Malformed Codex app-server frame");
            }
        }
    };

    CodexHarness::CodexHarness(CodexThreadOptions options, std::size_t max_frame_bytes)
        : impl_(std::make_unique<Impl>())
    {
        impl_->options = std::move(options);
        impl_->max_frame_bytes = max_frame_bytes;
    }

    CodexHarness::~CodexHarness() = default;

    std::expected<std::string, std::string> CodexHarness::initialize()
    {
        auto& s = *impl_;
        if (s.state != Impl::State::Created)
            return std::unexpected("Codex initialization already started");
        if (s.options.cwd.empty() || s.options.client_version.empty() || s.max_frame_bytes == 0 ||
            (s.options.resume_thread_id && s.options.resume_thread_id->empty()))
            return std::unexpected("Codex requires cwd, client version, nonzero frame limit and a nonempty resume id");
        s.state = Impl::State::Initializing;
        return s.request(
            Impl::Request::Initialize, "initialize",
            {{"clientInfo", {{"name", "kaarne"}, {"title", "Kaarne"}, {"version", s.options.client_version}}}});
    }

    std::expected<std::string, std::string> CodexHarness::start_turn(std::string_view text, std::string_view extra_text)
    {
        auto& s = *impl_;
        if (!ready())
            return std::unexpected("Codex is not ready for a new turn");
        if (text.empty())
            return std::unexpected("Codex text turn is empty");
        s.state = Impl::State::Turning;
        s.turn_finished = false;
        s.turn_started = false;
        Json params{{"threadId", s.thread}, {"input", Json::array({{{"type", "text"}, {"text", text}}})}};
        if (!extra_text.empty())
            params["input"].push_back({{"type", "text"}, {"text", extra_text}});
        if (s.options.effort && !s.options.effort->empty())
            params["effort"] = *s.options.effort;
        return s.request(Impl::Request::Turn, "turn/start", std::move(params));
    }

    std::expected<std::string, std::string> CodexHarness::interrupt()
    {
        auto& s = *impl_;
        if (s.state != Impl::State::Turning || s.turn.empty() || s.turn_finished ||
            s.has_pending(Impl::Request::Interrupt))
            return std::unexpected("Codex has no interruptible turn or an interrupt is already pending");
        return s.request(Impl::Request::Interrupt, "turn/interrupt", {{"threadId", s.thread}, {"turnId", s.turn}});
    }

    std::expected<std::string, std::string> CodexHarness::answer_approval(
        std::string_view id_json, std::string_view decision)
    {
        // Command / file-change approvals only (their result is a bare decision).
        if (const auto found = impl_->approvals.find(std::string(id_json));
            found != impl_->approvals.end() && found->second.method != kCommandApproval && found->second.method != kFileChangeApproval)
            return std::unexpected("This Codex request is not a command or file-change approval");
        return answer_request(id_json, Json{{"decision", decision}}.dump());
    }

    std::expected<std::string, std::string> CodexHarness::answer_request(
        std::string_view id_json, std::string_view result_json)
    {
        auto& s = *impl_;
        Json id;
        try
        {
            id = Json::parse(id_json);
        }
        catch (const Json::exception&)
        {
            return std::unexpected("Invalid Codex approval request ID");
        }
        if (!id.is_string() && !id.is_number_integer())
            return std::unexpected("Invalid Codex approval request ID");
        auto found = s.approvals.find(id.dump());
        if (found == s.approvals.end() || s.state != Impl::State::Turning || s.turn_finished ||
            (!s.turn.empty() && !found->second.turn_id.empty() && s.turn != found->second.turn_id))
            return std::unexpected("Codex approval request is stale or already answered");
        Json result;
        try
        {
            result = Json::parse(result_json);
        }
        catch (const Json::exception&)
        {
            return std::unexpected("The answer is not JSON");
        }
        if (auto checked = check_result(found->second.method, found->second.shape, result); !checked)
            return std::unexpected(checked.error()); // still pending: a schema-valid answer may follow
        const auto wire = Json{{"id", found->second.id}, {"result", std::move(result)}}.dump() + "\n";
        s.approvals.erase(found);
        return wire;
    }

    bool CodexHarness::approval_pending(std::string_view id_json) const
    {
        return impl_->approvals.contains(std::string(id_json));
    }

    std::vector<std::string> CodexHarness::decline_pending_approvals()
    {
        auto& s = *impl_;
        std::vector<std::string> frames;
        if (s.state == Impl::State::Failed)
        {
            s.approvals.clear();
            return frames;
        }
        for (const auto& [key, request] : s.approvals)
        {
            (void)key;
            frames.push_back(Json{{"id", request.id}, {"result", decline_result(request.method)}}.dump() + "\n");
        }
        s.approvals.clear();
        return frames;
    }

    CodexOutput CodexHarness::receive(std::string_view bytes)
    {
        CodexOutput output;
        auto& s = *impl_;
        while (!bytes.empty() && !failed())
        {
            const auto newline = bytes.find('\n');
            const auto count = newline == std::string_view::npos ? bytes.size() : newline;
            if (count > s.max_frame_bytes - s.buffer.size())
            {
                s.fail(output, "Codex frame exceeds the configured byte limit");
                break;
            }
            s.buffer.append(bytes.substr(0, count));
            if (newline == std::string_view::npos)
                break;
            auto line = std::exchange(s.buffer, {});
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (!line.empty())
                s.line(line, output);
            bytes.remove_prefix(count + 1);
        }
        return output;
    }

    CodexOutput CodexHarness::disconnect(std::string_view reason)
    {
        CodexOutput output;
        impl_->fail(output, reason);
        return output;
    }

    bool CodexHarness::ready() const
    {
        return impl_->state == Impl::State::Idle;
    }
    bool CodexHarness::failed() const
    {
        return impl_->state == Impl::State::Failed;
    }
    const std::string& CodexHarness::thread_id() const
    {
        return impl_->thread;
    }
    const CodexThreadOptions& CodexHarness::options() const
    {
        return impl_->options;
    }
    std::optional<std::string> CodexHarness::set_effort(std::string_view kaarne_effort, const std::vector<std::string>* advertised)
    {
        std::optional<std::string> previous = impl_->options.effort;
        impl_->options.effort = kaarne_effort.empty() ? std::nullopt : codex_reasoning_effort(kaarne_effort, advertised);
        return previous;
    }
    const std::string& CodexHarness::cli_version() const
    {
        return impl_->cli_version;
    }
    const CodexStartFacts& CodexHarness::start_facts() const
    {
        return impl_->start_facts;
    }
    const CodexMcpObservation& CodexHarness::kaarne_mcp() const
    {
        return impl_->kaarne_mcp;
    }
    const std::string& CodexHarness::turn_id() const
    {
        return impl_->turn;
    }
} // namespace kaarne::Orchestrator
