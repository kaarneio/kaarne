// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon's side
// of Orchestrator/MemoryContextInjection.hpp: what a Codex session's turn is
// given in place of the Claude hooks it cannot have.
//
//   codex_memory_context()  runs the REGISTERED `session` tool's digest
//       (trigger UserPromptSubmit) and recall handlers -- the same handlers,
//       arguments and scope a Claude hook's nested Kaarne server runs -- and
//       joins their texts. ToolsMemory.cpp is not changed for this.
//   MemoryContextService    one Server-owned thread that runs those calls
//       for every SessionDelivery worker, with a bounded wait on the worker's
//       side (see the class comment for the lock reasoning).

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/MemoryContextInjection.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace kaarne::Mcp
{
    struct ToolDeps;

    // One Codex turn's digest + recall, exactly as the Claude hooks ask for
    // them (KaarneInitHooks.cpp write_claude_settings_hooks):
    //   digest {action:"digest", agentId, sessionId, trigger:"UserPromptSubmit"}
    //   recall {action:"recall", agentId, sessionId, prompt}
    // with sessionId = request.thread_id (Claude's ${session_id}), agentId =
    // request.agent_id (non-empty -- a native sub-agent -- returns "" before
    // any handler runs, the decline Claude's hooks get from the handlers),
    // no hookOutput (plain text), and the same scope as the digest: `workspace` = the
    // session's recorded launch workspace when it has one (never `repo`, never
    // `cwd`); without one, the handlers' own default for a nested session
    // (deps.own_agent_session_id = request.session_id on the stdio context --
    // the identity a Codex session's own nested Kaarne server would have).
    // Called with dispatch_mutex_ held and deps.dispatch_mutex_held_by_caller
    // set, like any tool call: the handlers release it around their
    // write-queue waits and never touch the AgentSessionRegistry. Returns empty
    // text when both are silent (the common case after the first turn).
    // Writes no served-ledger row. What the handlers would have marked
    // comes back in .served, for the delivery worker to write at acceptance.
    [[nodiscard]] std::expected<Orchestrator::MemoryContext, Error> codex_memory_context(ToolDeps& deps, const Orchestrator::MemoryContextRequest& request);

    // LOCKS. A SessionDelivery worker asks for the context of the turn it is
    // about to start; it may hold its own protocol_dispatch_mutex_ (a Codex
    // session with tool receipts) and must never take Server::dispatch_mutex_
    // itself -- an owner operation holding dispatch_mutex_ while it waits for
    // protocol_dispatch_mutex_ would close a cycle. So the worker only waits
    // on THIS service, bounded (`bound`, and its own stop token); the service
    // thread takes dispatch_mutex_ like any route. Worst case for such a
    // cycle: one turn delivered `bound` late without its context, never a
    // hang. A request whose waiter already gave up is skipped (checked again
    // by the runner once it holds dispatch_mutex_, via `still_wanted`).
    class MemoryContextService
    {
    public:
        // Runs on the service thread. `still_wanted` is false once the waiter
        // timed out or stopped; a runner checks it after taking its locks.
        using Runner = std::function<std::expected<Orchestrator::MemoryContext, Error>(
            const Orchestrator::MemoryContextRequest&, const std::function<bool()>& still_wanted)>;

        // Claude's hook entries carry a 5 s timeout; the same bound here.
        static constexpr std::chrono::milliseconds kDefaultBound{5000};

        explicit MemoryContextService(Runner runner, std::chrono::milliseconds bound = kDefaultBound);
        ~MemoryContextService();

        MemoryContextService(const MemoryContextService&) = delete;
        MemoryContextService& operator=(const MemoryContextService&) = delete;

        // Idempotent. Joins the thread; every waiter (now or later) gets an
        // Error at once, so after stop() the runner never runs again.
        void stop();

        // The callable AgentSessionRegistry::set_memory_context_provider
        // takes. Holds the shared state only (never this object), so it stays
        // safe -- answering an Error -- after stop() or destruction.
        [[nodiscard]] Orchestrator::MemoryContextProvider provider() const;

    private:
        struct Pending
        {
            Orchestrator::MemoryContextRequest request;
            std::optional<std::expected<Orchestrator::MemoryContext, Error>> result;
            bool abandoned = false;
        };
        struct State
        {
            std::mutex mutex;
            std::condition_variable_any cv;
            std::deque<std::shared_ptr<Pending>> queue;
            bool stopped = false;
            Runner runner;
            std::chrono::milliseconds bound{};
        };

        static std::expected<Orchestrator::MemoryContext, Error> request(
            const std::shared_ptr<State>& state, const Orchestrator::MemoryContextRequest& request, std::stop_token stop);
        static void run(const std::shared_ptr<State>& state, std::stop_token stop);

        std::shared_ptr<State> state_;
        std::jthread worker_;
    };
} // namespace kaarne::Mcp
