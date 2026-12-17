// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/CodexMemoryContext.hpp"

#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <exception>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] std::string result_text(const nlohmann::json& result)
        {
            if (!result.is_object() || result.value("isError", false) || !result.contains("content") || !result.at("content").is_array())
            {
                return {};
            }
            // A decline (digest explains itself in text) is silence for a turn.
            if (result.contains("structuredContent") && result.at("structuredContent").is_object() &&
                result.at("structuredContent").value("declined", false))
            {
                return {};
            }
            std::string text;
            for (const auto& part : result.at("content"))
            {
                if (part.is_object() && part.value("type", std::string{}) == "text" && part.contains("text") && part.at("text").is_string())
                {
                    text += part.at("text").get<std::string>();
                }
            }
            return text;
        }
    } // namespace

    std::expected<Orchestrator::MemoryContext, Error> codex_memory_context(ToolDeps& deps, const Orchestrator::MemoryContextRequest& request)
    {
        if (request.session_id.empty() || request.thread_id.empty() || request.prompt.empty())
        {
            return Orchestrator::MemoryContext{};
        }
        // Native harness sub-agents: declined before any handler runs (the
        // handlers would decline too, but digest's decline is
        // an explanatory text, never something to put in front of a turn).
        if (!request.agent_id.empty())
        {
            return Orchestrator::MemoryContext{};
        }
        const auto& tools = Server::tool_registry();
        const auto session_tool = std::find_if(tools.begin(), tools.end(), [](const Server::Tool& tool) { return tool.name == "session"; });
        if (session_tool == tools.end())
        {
            return std::unexpected(Error{.code = 0, .message = "codex memory context: the session tool is not registered"});
        }
        auto recorded = Storage::get_agent_session_scope(deps.db, request.session_id);
        if (!recorded)
        {
            return std::unexpected(recorded.error());
        }

        // The identity a Codex session's own nested Kaarne server has: the
        // operator on stdio, owned by this session's row.
        deps.own_agent_session_id = request.session_id;
        const CallContext context{.principal = std::nullopt, .transport = CallContext::Transport::Stdio};

        nlohmann::json digest{
            {"action", "digest"},
            {"agentId", request.agent_id},
            {"sessionId", request.thread_id},
            {"trigger", "UserPromptSubmit"},
        };
        nlohmann::json recall{
            {"action", "recall"},
            {"agentId", request.agent_id},
            {"sessionId", request.thread_id},
            {"prompt", request.prompt},
        };
        // workspace-only, from the launch -- never repo,
        // never cwd.
        if (*recorded && !(*recorded)->workspace_slug.empty())
        {
            digest["workspace"] = (*recorded)->workspace_slug;
            recall["workspace"] = (*recorded)->workspace_slug;
        }

        Orchestrator::MemoryContext out;
        // The handlers collect their served-ledger marks here;
        // the worker writes them when the turn is accepted. `deps` outlives this
        // call in a test's hands, `out` does not.
        struct DeferMarks
        {
            ToolDeps& deps;
            ~DeferMarks() { deps.deferred_served_marks = nullptr; }
        } defer_marks{deps};
        deps.deferred_served_marks = &out.served;
        for (const auto* arguments : {&digest, &recall})
        {
            auto result = session_tool->handler(deps, *arguments, context);
            if (!result)
            {
                return std::unexpected(result.error());
            }
            auto text = result_text(*result);
            if (text.empty())
            {
                continue;
            }
            if (!out.text.empty())
            {
                out.text += "\n\n";
            }
            out.text += text;
        }
        return out;
    }

    MemoryContextService::MemoryContextService(Runner runner, std::chrono::milliseconds bound) : state_(std::make_shared<State>())
    {
        state_->runner = std::move(runner);
        state_->bound = bound;
        worker_ = std::jthread([state = state_](std::stop_token stop) { run(state, std::move(stop)); });
    }

    MemoryContextService::~MemoryContextService()
    {
        stop();
    }

    void MemoryContextService::stop()
    {
        {
            const std::lock_guard lock(state_->mutex);
            state_->stopped = true;
        }
        state_->cv.notify_all();
        worker_.request_stop();
        if (worker_.joinable())
        {
            worker_.join();
        }
    }

    Orchestrator::MemoryContextProvider MemoryContextService::provider() const
    {
        return [state = state_](const Orchestrator::MemoryContextRequest& request, std::stop_token stop) {
            return MemoryContextService::request(state, request, std::move(stop));
        };
    }

    std::expected<Orchestrator::MemoryContext, Error> MemoryContextService::request(
        const std::shared_ptr<State>& state, const Orchestrator::MemoryContextRequest& request, std::stop_token stop)
    {
        std::unique_lock lock(state->mutex);
        if (state->stopped)
        {
            return std::unexpected(Error{.code = 0, .message = "memory context service stopped"});
        }
        auto pending = std::make_shared<Pending>();
        pending->request = request;
        state->queue.push_back(pending);
        state->cv.notify_all();
        (void)state->cv.wait_for(lock, stop, state->bound, [&] { return pending->result.has_value() || state->stopped; });
        if (pending->result)
        {
            return std::move(*pending->result);
        }
        pending->abandoned = true;
        if (stop.stop_requested())
        {
            return std::unexpected(Error{.code = 0, .message = "memory context abandoned: the delivery worker is stopping"});
        }
        if (state->stopped)
        {
            return std::unexpected(Error{.code = 0, .message = "memory context service stopped"});
        }
        return std::unexpected(
            Error{.code = 0, .message = "memory context timed out after " + std::to_string(state->bound.count()) + " ms"});
    }

    void MemoryContextService::run(const std::shared_ptr<State>& state, std::stop_token stop)
    {
        while (true)
        {
            std::shared_ptr<Pending> pending;
            {
                std::unique_lock lock(state->mutex);
                state->cv.wait(lock, stop, [&] { return state->stopped || !state->queue.empty(); });
                if (state->stopped || stop.stop_requested())
                {
                    return; // every waiter sees `stopped`
                }
                pending = std::move(state->queue.front());
                state->queue.pop_front();
                if (pending->abandoned)
                {
                    continue;
                }
            }
            const std::function<bool()> still_wanted = [&] {
                const std::lock_guard lock(state->mutex);
                return !pending->abandoned && !state->stopped;
            };
            std::expected<Orchestrator::MemoryContext, Error> result = Orchestrator::MemoryContext{};
            try
            {
                result = state->runner(pending->request, still_wanted);
            }
            catch (const std::exception& error)
            {
                result = std::unexpected(Error{.code = 0, .message = std::string("memory context threw: ") + error.what()});
            }
            catch (...)
            {
                result = std::unexpected(Error{.code = 0, .message = "memory context threw a non-standard exception"});
            }
            {
                const std::lock_guard lock(state->mutex);
                pending->result = std::move(result);
            }
            state->cv.notify_all();
        }
    }
} // namespace kaarne::Mcp
