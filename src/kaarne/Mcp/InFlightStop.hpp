// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <expected>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    // Idempotent stop, process-wide.
    // A caller's `orchestrator stop` can
    // legitimately take up to RegistryProxyClient's own 60s read timeout
    // (a proxied cascade against a nested session); if the CALLER times out
    // first (a 70s client-side ceiling, per the task note) and retries, the
    // retry used to run a SECOND full cascade concurrently with the first
    // still in-flight one -- redundant (AgentSessionRegistry::stop() on an
    // already-stopping/already-stopped session is a harmless no-op at the
    // registry level) but doubling the dispatch_mutex_-unlocked wait and
    // log noise for zero benefit, and, at 200+ live descendants, doubling
    // real kill_descendant_tree work against a tree the first call is
    // already tearing down.
    //
    // Keyed by (scope, session_id), TWO independent process-wide trackers
    // (function-local statics, InFlightStop.cpp) — NOT one shared keyspace.
    // A first version shared a single tracker across both callers (the
    // orchestrator(action="stop") tool handler, ToolsOrchestrator.cpp, and
    // the daemon's own POST /internal/agent-processes/:id/stop route,
    // ApiRoutes.cpp) and a live test (orchestrator_tool_test.cpp's own
    // cross-server proxy case (d)) caught the real bug that shape causes:
    // the tool handler's own cascade for session_id X calls INTO the
    // daemon route for that SAME X as part of doing its own work (should_
    // proxy_to_daemon's whole point) — with one shared keyspace, the
    // daemon route's own call becomes a JOINER waiting on the very future
    // the tool handler (still blocked on that same HTTP call) is the sole
    // owner of: a guaranteed self-deadlock, reproduced as a hang that
    // starved the test process into a SIGSEGV under load. `scope` (a
    // short, constant tag — "tool" vs "daemon", see each caller's own
    // constant) keeps the two call LAYERS from ever joining each other,
    // while still letting two callers at the SAME layer (two tool-path
    // retries, or two daemon-route retries, racing on the same
    // session_id) join correctly — which is the whole point of this
    // primitive. In production this collision could never happen at all
    // (the tool handler and the daemon route always run in SEPARATE OS
    // processes, each with its own tracker) — it was a same-process test
    // artifact PLUS a real latent hazard: a daemon process that also
    // serves the `orchestrator` tool locally (should_proxy_to_daemon()
    // false, the local/non-proxied branch) genuinely does host both
    // layers in one process.
    //
    // start_or_join_in_flight_stop(scope, session_id): if a stop for this
    // (scope, session_id) is already in flight, returns a shared_future to
    // wait on — bounded only by the CALLER's own timeout (this imposes
    // none of its own; a caller that must not block forever should wrap
    // the wait itself, e.g. via wait_for_in_flight_stop below). If nothing
    // is in flight, marks (scope, session_id) in-flight and returns
    // std::nullopt — the caller now OWNS this entry and MUST call
    // finish_in_flight_stop(scope, session_id, result) exactly once, from
    // every return path — InFlightStopOwner (below) is that RAII guard,
    // now actually used at both real call sites (ToolsOrchestrator.cpp/
    // ApiRoutes.cpp), not just recommended in prose here. Without it (or
    // if a caller bypasses it and forgets a return path), every joiner
    // (and the next real stop attempt for this scope/session_id) hangs
    // forever.
    [[nodiscard]] std::optional<std::shared_future<std::expected<nlohmann::json, Error>>> start_or_join_in_flight_stop(
        std::string_view scope, const std::string& session_id);

    // Resolves and clears the in-flight entry (scope, session_id)'s owner
    // holds (see start_or_join_in_flight_stop's own contract) — every
    // joined waiter's shared_future resolves to `result`, and the entry is
    // removed so the NEXT stop attempt for this scope/session_id (after
    // this one has genuinely finished — "a stop after a completed stop" —
    // starts fresh rather than joining a stale, already-resolved future
    // forever. A no-op if (scope, session_id) has no in-flight entry
    // (defensive — should never happen given the contract above, but must
    // never crash a stop that otherwise genuinely succeeded).
    void finish_in_flight_stop(std::string_view scope, const std::string& session_id, std::expected<nlohmann::json, Error> result);

    // BOTH real
    // call sites used to call finish_in_flight_stop on a plain "next line"
    // after the cascade body's lambda, with no protection at all against
    // an exception escaping that lambda — Server.cpp's own top-level catch
    // (:1868-1877) would stop the exception from crashing the process, but
    // the in-flight entry this call owned was NEVER resolved, so every
    // later joiner (including the caller's own retry after its client-side
    // timeout) blocked on
    // start_or_join_in_flight_stop's returned future FOREVER: a wedge
    // generator inside the wedge fix.
    //
    // InFlightStopOwner closes that gap with RAII: construct one
    // immediately after start_or_join_in_flight_stop returns std::nullopt
    // (this call is now the owner) — same (scope, session_id) pair — then
    // call set_result(...) on every return path once the cascade body has
    // produced its real outcome. If the guard is destroyed WITHOUT
    // set_result ever having run (an exception unwinding through it, or a
    // return path some future edit forgets to route through set_result),
    // the destructor itself calls finish_in_flight_stop with a structured
    // internal-error result — every joiner (and the next real stop
    // attempt for this scope/session_id) unblocks with an honest error
    // instead of hanging, and the exception (if any) keeps propagating
    // exactly as it did before this guard existed — a destructor running
    // during stack unwinding never stops the unwind.
    //
    // Move-only would add nothing here (every real use constructs one
    // local guard and lets it live out the enclosing scope) — copy AND
    // move are both deleted so a call site can't accidentally duplicate
    // ownership of the same entry.
    class InFlightStopOwner
    {
    public:
        InFlightStopOwner(std::string scope, std::string session_id);
        ~InFlightStopOwner();

        InFlightStopOwner(const InFlightStopOwner&) = delete;
        InFlightStopOwner& operator=(const InFlightStopOwner&) = delete;
        InFlightStopOwner(InFlightStopOwner&&) = delete;
        InFlightStopOwner& operator=(InFlightStopOwner&&) = delete;

        // Resolves the owned in-flight entry with `result` and marks this
        // guard finished — the destructor becomes a no-op afterwards. Must
        // be called at most once; calling it twice would double-resolve
        // an already-erased entry, which finish_in_flight_stop's own
        // defensive no-op tolerates but which is still a caller bug.
        void set_result(std::expected<nlohmann::json, Error> result);

    private:
        std::string scope_;
        std::string session_id_;
        bool finished_ = false;
    };

    // Timeout for a JOINER's own wait on an already-in-flight stop —
    // start_or_join_in_flight_stop itself imposes none (its own header
    // comment). 90s = RegistryProxyClient's own 60s read timeout (a
    // proxied cascade against a nested session can legitimately take that
    // long) plus a 30s margin, so a joiner
    // doesn't time out strictly before the owner's own proxied call could
    // legitimately still be running.
    inline constexpr std::chrono::seconds kInFlightStopJoinTimeout{90};

    // Waits on `joined` (as returned by start_or_join_in_flight_stop) up
    // to `timeout` (defaults to kInFlightStopJoinTimeout; callers other
    // than tests should not override it). On timeout, returns a clear
    // "stop still in flight for <session_id> ... after Ns" error WITHOUT
    // disturbing the entry itself — it stays owned by the original
    // attempt, which keeps running and will eventually resolve it itself
    // (or have its own InFlightStopOwner's destructor do so if it throws).
    // A caller that receives this timeout error should surface it to its
    // own caller rather than retry immediately — retrying just creates
    // another joiner on the same still-running attempt, not a fresh one.
    [[nodiscard]] std::expected<nlohmann::json, Error> wait_for_in_flight_stop(
        std::shared_future<std::expected<nlohmann::json, Error>>& joined, std::string_view scope, const std::string& session_id,
        std::chrono::milliseconds timeout = std::chrono::duration_cast<std::chrono::milliseconds>(kInFlightStopJoinTimeout));

    // Test-only fault injection (exception-injection
    // requirement): when set, BOTH real call sites (ToolsOrchestrator.cpp's
    // handle_orchestrator_stop_action, ApiRoutes.cpp's daemon /stop route)
    // invoke this at the very start of their own cascade body, immediately
    // after becoming the in-flight owner — see each site's own call to
    // invoke_stop_cascade_fault_injector_for_test. Lets a test simulate "a
    // real cascade failure" (an exception from cascade_stop_descendants or
    // AgentSessionRegistry::stop, neither of which is practical to force to
    // throw directly in a unit test) without needing one. Real production
    // builds never set this — the default is an empty std::function, so
    // invoke_stop_cascade_fault_injector_for_test is a cheap no-op unless a
    // test opts in. `scope` lets a test fault only one call site's own
    // cascade even though both funnel through the same free function.
    void set_stop_cascade_fault_injector_for_test(std::function<void(std::string_view scope, const std::string& session_id)> hook);
    void invoke_stop_cascade_fault_injector_for_test(std::string_view scope, const std::string& session_id);

    // Test-only: clears every in-flight entry in every scope, AND the
    // fault injector above. Doctest binaries share these process-wide
    // trackers across every TEST_CASE that touches them — without this, a
    // test that (deliberately, to exercise a specific race or failure)
    // leaves an entry in flight, or a fault injector armed, would leak it
    // into every later test case in the same process.
    void reset_in_flight_stops_for_test();
} // namespace kaarne::Mcp
