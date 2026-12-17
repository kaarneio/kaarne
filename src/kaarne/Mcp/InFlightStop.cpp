// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/InFlightStop.hpp"

#include "kaarne/Mcp/Error.hpp"

#include <mutex>
#include <unordered_map>
#include <utility>

namespace kaarne::Mcp
{
    namespace
    {
        struct InFlightStopState
        {
            std::mutex mutex;
            std::unordered_map<std::string, std::shared_future<std::expected<nlohmann::json, Error>>> futures;
            std::unordered_map<std::string, std::promise<std::expected<nlohmann::json, Error>>> promises;
        };

        // Two independent states, not a (scope, session_id)-keyed single
        // map -- see InFlightStop.hpp's own header comment on `scope` for
        // why the tool-path and daemon-route callers must never be able to
        // join each other. Function-local statics (not namespace-scope
        // globals), same "construct on first use, destroy in reverse order
        // at static teardown" reasoning every other process-wide singleton
        // in this codebase already leans on.
        InFlightStopState& tool_state()
        {
            static InFlightStopState instance;
            return instance;
        }

        InFlightStopState& daemon_state()
        {
            static InFlightStopState instance;
            return instance;
        }

        // `scope` is a short, constant tag every real caller passes as a
        // string literal ("tool"/"daemon") -- see each caller's own
        // constant (ToolsOrchestrator.cpp/ApiRoutes.cpp). Any OTHER value
        // is refused (falls back to tool_state()) rather than silently
        // creating a third, unintended keyspace -- defensive, should never
        // trigger given the two real callers.
        InFlightStopState& state_for_scope(std::string_view scope)
        {
            if (scope == "daemon")
            {
                return daemon_state();
            }
            return tool_state();
        }

        // Test-only fault injector storage -- see InFlightStop.hpp's own
        // header comment on set_/invoke_stop_cascade_fault_injector_for_
        // test. A separate mutex from InFlightStopState's own: this hook
        // is read/written independently of any particular (scope,
        // session_id) entry.
        std::mutex& fault_injector_mutex()
        {
            static std::mutex instance;
            return instance;
        }

        std::function<void(std::string_view, const std::string&)>& fault_injector_hook()
        {
            static std::function<void(std::string_view, const std::string&)> instance;
            return instance;
        }
    } // namespace

    std::optional<std::shared_future<std::expected<nlohmann::json, Error>>> start_or_join_in_flight_stop(
        std::string_view scope, const std::string& session_id)
    {
        auto& s = state_for_scope(scope);
        std::lock_guard<std::mutex> lock(s.mutex);
        if (auto it = s.futures.find(session_id); it != s.futures.end())
        {
            return it->second;
        }
        std::promise<std::expected<nlohmann::json, Error>> promise;
        s.futures.emplace(session_id, promise.get_future().share());
        s.promises.emplace(session_id, std::move(promise));
        return std::nullopt;
    }

    void finish_in_flight_stop(std::string_view scope, const std::string& session_id, std::expected<nlohmann::json, Error> result)
    {
        auto& s = state_for_scope(scope);
        std::promise<std::expected<nlohmann::json, Error>> promise;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            auto it = s.promises.find(session_id);
            if (it == s.promises.end())
            {
                return; // defensive -- see this function's own header comment.
            }
            promise = std::move(it->second);
            s.promises.erase(it);
            // Erased BEFORE set_value (below, outside the lock) so a new
            // start_or_join_in_flight_stop call for this scope/session_id
            // right after this point starts a fresh entry rather than ever
            // seeing a half-torn-down one -- see finish_in_flight_stop's
            // own header comment ("a stop after a completed stop" case).
            s.futures.erase(session_id);
        }
        promise.set_value(std::move(result));
    }

    InFlightStopOwner::InFlightStopOwner(std::string scope, std::string session_id)
        : scope_(std::move(scope)), session_id_(std::move(session_id))
    {
    }

    InFlightStopOwner::~InFlightStopOwner()
    {
        if (finished_)
        {
            return;
        }
        // Reached only when set_result was never called -- an exception
        // escaping the cascade body between construction and set_result,
        // or (should never happen, but this is the safety net) a return
        // path some future edit forgets to route through set_result. Runs
        // during normal destruction OR during stack unwinding from an
        // in-flight exception; either way, resolving the entry here first
        // and letting the exception (if any) keep propagating afterwards
        // is exactly what stops every joiner (and the next real stop
        // attempt for this scope/session_id) from hanging forever -- see
        // this class's own header comment in InFlightStop.hpp.
        finish_in_flight_stop(
            scope_, session_id_,
            std::unexpected(make_internal_error(
                "orchestrator stop for \"" + session_id_ + "\" (scope=" + scope_
                + ") did not resolve its own in-flight entry before returning -- an exception (or an "
                  "unhandled return path) escaped the stop cascade; this entry has been resolved with this "
                  "error so joiners and the next stop attempt do not hang forever")));
    }

    void InFlightStopOwner::set_result(std::expected<nlohmann::json, Error> result)
    {
        finish_in_flight_stop(scope_, session_id_, std::move(result));
        finished_ = true;
    }

    std::expected<nlohmann::json, Error> wait_for_in_flight_stop(
        std::shared_future<std::expected<nlohmann::json, Error>>& joined, std::string_view scope, const std::string& session_id,
        std::chrono::milliseconds timeout)
    {
        if (joined.wait_for(timeout) != std::future_status::ready)
        {
            return std::unexpected(make_internal_error(
                "stop still in flight for \"" + session_id + "\" (scope=" + std::string(scope) + ") after "
                + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(timeout).count())
                + "s -- the original attempt is still running and owns this entry; it will resolve it itself, retrying "
                  "immediately just joins the same still-running attempt again"));
        }
        return joined.get();
    }

    void set_stop_cascade_fault_injector_for_test(std::function<void(std::string_view, const std::string&)> hook)
    {
        std::lock_guard<std::mutex> lock(fault_injector_mutex());
        fault_injector_hook() = std::move(hook);
    }

    void invoke_stop_cascade_fault_injector_for_test(std::string_view scope, const std::string& session_id)
    {
        std::function<void(std::string_view, const std::string&)> hook_copy;
        {
            std::lock_guard<std::mutex> lock(fault_injector_mutex());
            hook_copy = fault_injector_hook();
        }
        if (hook_copy)
        {
            hook_copy(scope, session_id);
        }
    }

    void reset_in_flight_stops_for_test()
    {
        for (InFlightStopState* s : {&tool_state(), &daemon_state()})
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->futures.clear();
            s->promises.clear();
        }
        set_stop_cascade_fault_injector_for_test(nullptr);
    }
} // namespace kaarne::Mcp
