// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The I/O half of the
// context preflight: gathers the launch payload for a launch that is about
// to happen (the served tools/list, the guidance files in its working
// directory, the composed instruction pieces) and probes a local endpoint
// over the network (OllamaClient / LlamaServerClient), then hands the
// facts to Orchestrator::decide_context_preflight (pure).
//
// LOCKING CONTRACT: run_launch_preflight performs blocking HTTP round-trips
// for an ollama / llama_server endpoint and knows nothing about
// dispatch_mutex_. Every caller copies its inputs into a
// LaunchPreflightRequest while it holds the lock, RELEASES the lock
// (unlock_dispatch_for_slow_io / UnlockForSlowIo) around this call, and
// re-validates whatever it read before the unlock afterwards. It reads no
// database, no registry and no WriteQueue -- only its request, the
// filesystem (guidance files) and the network.
//
// Kept in kaarne_mcp (not next to ContextPreflight in kaarne_orchestrator):
// the Orchestrator library does not link kaarne_providers, and the served
// tools/list is a Server static.

#include "kaarne/Orchestrator/ContextPreflight.hpp"
#include "kaarne/Orchestrator/LaunchInstructions.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    struct EndpointRow;
}

namespace kaarne::Mcp
{
    struct ToolDeps;

    struct LaunchPreflightRequest
    {
        Orchestrator::PreflightEndpoint endpoint;
        std::string token; // the endpoint's own bearer token ("" = none)
        std::string model; // what the session will ask for ("" = harness default)
        std::string harness = "claude_code";
        Orchestrator::InstructionMode mode = Orchestrator::InstructionMode::Replace;
        std::string endpoint_system_prompt;
        std::string role_text;
        std::string launch_context;
        std::optional<std::vector<std::string>> allowed_tools; // nullopt = unrestricted
        std::string working_dir; // UTF-8; guidance files are read from here
        std::optional<std::int64_t> recorded_context_tokens; // resume only
        bool override_requested = false;
    };

    [[nodiscard]] Orchestrator::PreflightEndpoint preflight_endpoint_from_row(const Storage::EndpointRow& row);

    // A profile's allowed_tools_json as names; nullopt when empty/not an array.
    [[nodiscard]] std::optional<std::vector<std::string>> preflight_allowed_tools(const std::string& allowed_tools_json);

    // Cheap and lock-safe: does this endpoint need the preflight at all (no
    // I/O). A Skipped endpoint never reaches run_launch_preflight's probe.
    [[nodiscard]] bool launch_preflight_applies(const Orchestrator::PreflightEndpoint& endpoint);

    // The whole preflight. NETWORK I/O for ollama/llama_server endpoints --
    // call with dispatch_mutex_ released (see the contract above).
    [[nodiscard]] Orchestrator::PreflightResult run_launch_preflight(const LaunchPreflightRequest& request);

    // The tools/list result exactly as Server serves it (`{"tools":[...]}`).
    [[nodiscard]] std::string served_tools_list_json();

    // ---- the org chart at launch ----
    //
    // Resolve the chart (task -> plan -> workspace default -> none), find
    // the node, count it, apply its caps. Enforce refuses, advise
    // warns, a launch the chart has no node for is tagged `unassigned` and never
    // refused. No chart at all: nothing changes (never forced).
    // Depth, can_delegate and the instance caps are checked before this and are
    // untouched either way.
    //
    // UNLIKE run_launch_preflight above, this half reads the database (deps.db,
    // with the dispatch mutex held like every other read of the launch path) and
    // does one WriteQueue round-trip, itself under UnlockForSlowIo. The caller
    // holds the returned gate until the launch returns: its reservation is what
    // keeps two racing launches from both taking a node's last slot (see
    // Storage::reserve_org_node_slot).
    //
    // WHAT A CAP COUNTS. Every number is running + sleeping + still launching:
    //   maxLive          this node's sessions
    //   stopLaunchingAt  the same count; the slots above it are kept for rotation
    //   maxChildren      the LAUNCHER's node: its children on any node, the lower
    //                    of the chart's number and max_children_per_parent
    //   maxPerParent     this node's sessions under this launcher
    //   maxShare         refused when (variant + 1) / (live + 1) > share, so the
    //                    share stays true after the launch. A launch onto a node
    //                    with nobody live is admitted: there is no share yet.
    //   variants[]       a variant outside a node's non-empty list is a violation
    //   launchNeedsOkFrom  met by a launcher sitting on that node, by the
    //                    operator, or by a live launch grant the
    //                    OK node issued to the launcher's lineage: looked up in the
    //                    reservation's transaction and spent there only once every
    //                    cap admitted (a refused cap leaves it; advise never spends
    //                    one). A spawn that fails after the gate has spent it.
    // mayLaunch steers finding the node; it refuses nothing.
    //
    // BUDGET. A node with `per: node`
    // whose day has reached refuseAt is one more violation, in the same sentence
    // shape: "node overseer: cacheRead 3.1 M of 3.0 M/day". A node with `per: session`
    // is refused while a live lineage on it has reached refuseAt, naming that lineage.
    // A rotation successor's budget is not checked: its lineage's counter is, at its
    // next wake (its maxLive is, by the rotation rule below).
    //
    // ROTATION SUCCESSORS. A lineage is ONE slot:
    // a successor replaces its predecessor, so the count leaves out every row of its
    // lineage and asks whether anyone ELSE already fills the node. A lineage is never
    // refused by its own slot; at maxLive 6 with 6 live it rotates, and it is refused
    // only with 6 others (maxLive lowered under a running node, a launch in flight).
    // maxLive alone: stopLaunchingAt keeps room for exactly this, and the other caps
    // count nothing a replacement adds. From the chart's newest revision, as budgets.

    // Which node a launch sits on, and what could not be honoured on the way.
    struct ChartNodeChoice
    {
        const Storage::OrgChartNode* node = nullptr; // nullptr = unassigned; points into the chart passed in
        std::string problem;        // explicit `node=`: unknown, or not this launch's policy
        bool unknown_node = false;  // `problem` is a node the chart does not have
        std::string note;           // inference found several candidates (a warning, never a refusal)
    };

    // Pure. An explicit node wins and must carry this launch's policy. Otherwise:
    // the nodes of `policy_key`; under a launcher with a node, those reporting to
    // it or named in its mayLaunch are preferred; with no such preference, those
    // reporting to the user. One candidate is the node, none is unassigned,
    // several is unassigned with a note asking for `node=`.
    [[nodiscard]] ChartNodeChoice choose_chart_node(
        const Storage::OrgChart& chart, std::string_view explicit_node, std::string_view policy_key, std::string_view parent_node);

    struct ChartCapInput
    {
        const Storage::OrgChartNode& node;
        std::string_view variant_key;                     // "" = no variant
        const Storage::OrgChartNode* parent_node = nullptr; // the launcher's node, nullptr = none on this chart
        bool launcher_is_operator = false;
        std::int64_t max_children_per_parent = 0;         // the instance cap
        Storage::OrgNodeCounts counts;
        // A live launch grant from the OK node meets launchNeedsOkFrom.
        bool ok_given = false;
        std::string ok_detail; // appended to the OK sentence ("; no live grant ..."); "" = nothing to add
    };

    // Pure. Every violated cap, each one full sentence naming the node and the
    // number: "node overseer: 6 live (incl. 1 sleeping) of maxLive 6". Empty = within.
    // At or over maxLive, stopLaunchingAt is not named as well.
    [[nodiscard]] std::vector<std::string> chart_cap_violations(const ChartCapInput& input);

    // Pure. The rotation rule above; `counts` already leave the lineage out. "" = within.
    [[nodiscard]] std::string rotation_cap_violation(const Storage::OrgChartNode& node, const Storage::OrgNodeCounts& counts);

    // Pure. The predicate the launch gate, the batch check and the rotation rule hand to
    // OrgNodeSlotRequest::counts_unbound_here: does a live session with no chart binding sit on
    // `node_id`, i.e. is that the one node choose_chart_node picks for its policy under its parent's
    // node. Exported so GET org-charts/:name counts with the same rule and not a copy.
    // The result refers to `chart`: it must outlive every call.
    [[nodiscard]] std::function<bool(const Storage::OrgUnboundSession&)> unbound_counted_on(const Storage::OrgChart& chart, std::string node_id);

    // Would a successor of `predecessor` be refused right now? The sentence when an
    // ENFORCING chart says no; nullopt otherwise, also when anything cannot be read
    // (a chart is never what stops work by accident; the launch gate decides in the
    // end). Reads only.
    [[nodiscard]] std::optional<std::string> rotation_successor_refusal(
        Storage::Database& db, const Storage::AgentSessionRow& predecessor, const std::vector<std::string>& proven_dead_session_ids);

    // What the launch records on the row and answers with.
    struct ChartLaunchBinding
    {
        std::int64_t chart_id = 0;
        std::int64_t revision = 0;
        std::string chart_name;
        std::string source;      // kOrgChartSource*, or "rotation" for an inherited binding
        std::string enforcement; // enforce | advise
        std::string node;        // a node id or Storage::kOrgNodeUnassigned
        std::vector<std::string> warnings;
        // A rotation successor of a session a Maintainer assigned carries who assigned it
        // and when, as the predecessor's row has them. "" for every other launch (bound at launch, or not bound).
        std::string bound_by;
        std::string bound_at;
    };

    // The caller's hold on the node slot; released (posted, never waited on) on
    // destruction. By then the launch's own row exists, or the launch failed.
    class ChartLaunchGate
    {
    public:
        ChartLaunchGate() = default;
        ChartLaunchGate(ToolDeps& deps, std::optional<ChartLaunchBinding> binding, std::string reservation_key)
            : binding_(std::move(binding)), deps_(&deps), key_(std::move(reservation_key))
        {
        }
        ChartLaunchGate(const ChartLaunchGate&) = delete;
        ChartLaunchGate& operator=(const ChartLaunchGate&) = delete;
        ChartLaunchGate(ChartLaunchGate&& other) noexcept
            : binding_(std::move(other.binding_)), deps_(other.deps_), key_(std::exchange(other.key_, std::string{}))
        {
        }
        ChartLaunchGate& operator=(ChartLaunchGate&&) = delete;
        ~ChartLaunchGate();

        // nullopt = no chart governs this launch.
        [[nodiscard]] const std::optional<ChartLaunchBinding>& binding() const { return binding_; }

    private:
        std::optional<ChartLaunchBinding> binding_;
        ToolDeps* deps_ = nullptr;
        std::string key_;
    };

    struct ChartLaunchRequest
    {
        std::optional<std::int64_t> workspace_id;
        std::string task_id; // the launch's origin, when it is a task
        std::string plan_id; // the launch's origin, when it is a plan
        std::string explicit_node;
        std::string policy_key;  // "" = a launch with no role
        std::string variant_key;
        std::string variant_id;
        std::optional<std::string> parent_session_id; // nullopt = the operator
        const Storage::AgentSessionRow* parent_row = nullptr;
        std::vector<std::string> proven_dead_session_ids; // These hold no slot
        std::string stale_note; // appended to a refusal when such rows were discounted
        // Set only by the context-rotation path, never from an argument: the
        // successor takes the predecessor's binding as it stands, with no
        // re-resolution (a chart edit never re-parents or re-roles a running
        // session), and answers to maxLive by the rotation rule above. A predecessor
        // that is no longer live held no slot, so its successor also reserves one.
        const Storage::AgentSessionRow* rotation_predecessor = nullptr;
    };

    // The node budget line of `orchestrator get`: the day's four raw tiers and what
    // they have crossed. Nullopt when the node has no budget (or the chart cannot
    // be read). Reads only.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> node_budget_line(
        Storage::Database& db, std::int64_t chart_id, std::string_view node, std::string_view session_id, std::string_view day);

    // Dispatch mutex held on entry, as everywhere in the launch path. Refusals
    // are forbidden (a cap) or invalid params (`node=` that cannot mean anything).
    [[nodiscard]] std::expected<ChartLaunchGate, Error> run_chart_launch_gate(ToolDeps& deps, const ChartLaunchRequest& request);


    // Shared by the tool launch and POST /api/agent-sessions (one implementation). The running rows of this machine whose process is PROVEN dead (pid + start token, never an
    // image name; a row this process's registry still runs is live without an OS call): they hold no slot under the
    // instance caps, and the chart's node counts discount the same rows. The DB read runs under the dispatch mutex,
    // the OS calls with it released.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> proven_dead_running_session_ids(ToolDeps& deps);

    // "; not counted: N stale running row(s) ..." (empty for none) -- appended to a cap refusal so the reader can see
    // the stale rows were already discounted.
    [[nodiscard]] std::string stale_rows_note(std::size_t stale);

    // The daemon's reconcile pass: a row still
    // 'running' whose recorded process is proven gone by identity (the proven-dead check above: agent host and/or
    // session child, pid + start token, never an image name; this machine's rows only) is closed through the
    // ordinary exit write (Storage::update_agent_session 'exited', no exit code -- the same call a natural exit
    // makes, so closed_at, thread close, tool-call close and the lead's 'child' wake are the usual ones; a row that
    // had asked to sleep goes to 'sleeping' exactly as the natural-exit path does). A row this process's registry
    // still runs, a row with a live process and a row with NO recorded identity are never touched; the last are
    // listed in `no_identity`. The reason is a kaarne_context_note line appended to the row's transcript (the row
    // has no reason column) and the caller's log line. Bounded: at most `max_rows` rows in ONE writer job, the
    // rest counted in `deferred` for the next pass. The writer re-checks that each row is still running with the
    // identity that was judged; a row that moved is reported in `changed` and left alone. The worktree is not
    // reaped here (the stale-session reap owns that after its own age rule).
    inline constexpr std::size_t kStaleRunningRowsBatch = 32;
    inline constexpr std::string_view kStaleRunningClosedReason =
        "closed by the daemon: this session's row was still 'running' but its recorded process (pid + start token) is gone";
    struct StaleRunningRowsReport
    {
        std::vector<std::string> closed;
        std::vector<std::string> no_identity; // left running, listed
        std::vector<std::string> changed;     // moved between the scan and the write: left alone
        std::size_t deferred = 0;             // proven dead beyond the batch bound, next pass
    };
    [[nodiscard]] std::expected<StaleRunningRowsReport, Error> close_proven_dead_running_sessions(
        ToolDeps& deps, std::size_t max_rows = kStaleRunningRowsBatch);

    // One launch's hold on a slot under the two
    // instance caps (Storage::InstanceSessionCaps: max_running_sessions, default 16; max_children_per_parent,
    // default 8 -- kaarne_meta rows read at every launch, so a Settings edit applies without a restart).
    //
    // Why a reservation and not just a COUNT: a launch writes its own agent_session row only after worktree creation
    // and the spawn, with the dispatch mutex released in between -- two launches at once could each count 15 and both
    // spawn a 16th. acquire() takes a Storage::reserve_launch_slot row: one conditional INSERT that counts running
    // rows + live reservations, atomic across processes (SQLite's write lock; a Postgres advisory lock). The
    // reservation is released (posted, never waited on) when the object dies -- by then the launch's row exists or
    // the launch failed; the short overlap where both count errs toward refusing. A process that dies mid-launch
    // leaves a row that stops counting after Storage::kLaunchSlotTtlSeconds.
    // POST /api/agent-sessions takes the same hold (operator launch: no parent).
    class LaunchSlotReservation
    {
    public:
        explicit LaunchSlotReservation(ToolDeps& deps) : deps_(deps) {}
        LaunchSlotReservation(const LaunchSlotReservation&) = delete;
        LaunchSlotReservation& operator=(const LaunchSlotReservation&) = delete;
        ~LaunchSlotReservation();

        // Refuses (forbidden) when one more running session would exceed either cap, naming the current count and
        // the limit; otherwise holds a slot until this object dies. `parent_session_id` is the launching session
        // (nullopt for the operator: no per-parent cap).
        [[nodiscard]] std::expected<void, Error> acquire(
            const std::optional<std::string>& parent_session_id, const Storage::InstanceSessionCaps& caps);

        // The rows acquire() discounted: pass them on as ChartLaunchRequest::proven_dead_session_ids.
        [[nodiscard]] const std::vector<std::string>& proven_dead() const { return proven_dead_; }

    private:
        void release() noexcept;

        ToolDeps& deps_;
        std::string key_;
        std::vector<std::string> proven_dead_;
    };
    // ---- all-or-nothing pre-check of a batch ----
    // A dry run of run_chart_launch_gate over the launches one call is about to make
    // (fanout), in order, each counted on top of the ones before it: the sessions the
    // earlier members would add to a node, to their launcher's children and to a
    // variant's share. It reserves nothing (its one write is the posted notice of a
    // budget refusal), so a launch
    // still runs its own atomic gate and a racing launch from elsewhere can still
    // refuse one member. Where `enforce` would refuse a member it answers that
    // refusal -- the gate's own sentence, naming the node and the number -- led by
    // `action_label` and followed by which member of the batch it was and "nothing
    // was launched". `advise` and unassigned members never refuse. No chart: ok.
    [[nodiscard]] std::expected<void, Error> check_chart_launch_batch(
        ToolDeps& deps, const std::vector<ChartLaunchRequest>& requests, std::string_view action_label);

    // A Maintainer puts a running (or sleeping) session that has no node onto a node of the chart that
    // governs it: the chart the launch gate would resolve for the session's workspace and origin task or
    // plan. The row then carries the chart, its newest revision, the node, who assigned it and when, and a
    // rotation successor carries the same binding. The caller's own check (Maintainer; never an agent
    // session) is the route's and the tool's, not this function's.
    //
    // Refusals are forbidden, the sentence led by kOrgAssignRefusalPrefix, and nothing is written: the
    // session is not running; it already has a node; no chart governs it, or `chart_name` (the route's
    // chart) is not the one that does; the node is not in that chart's newest revision; the node's policy
    // is not the session's; the node is at maxLive, counted as a rotation counts it (everyone live on the
    // node besides this session's own lineage, the unbound sessions the gate places there and launches in
    // flight). Under `advise` the maxLive sentence is a warning on the result instead. A session not in
    // `workspace_id` (when set) or not known at all is not_found.
    //
    // Dispatch mutex held on entry, as in a launch; it is released around the proven-dead probe and the
    // write (one transaction: Storage::bind_agent_session_org_node).
    inline constexpr std::string_view kOrgAssignRefusalPrefix = "assign refused: ";

    struct OrgAssignRequest
    {
        std::string session_id;                   // an exact agent_session id
        std::string node;                         // a node id of the governing chart
        std::optional<std::int64_t> workspace_id; // the route's workspace: the session must be in it
        std::string chart_name;                   // the route's chart: "" = whatever chart governs the session
        std::string assigned_by;                  // "principal:<id>" or "operator"
    };

    struct OrgAssignResult
    {
        std::string session_id;
        std::int64_t chart_id = 0;
        std::string chart_name;
        std::int64_t revision = 0;
        std::string node;
        std::string bound_by;
        std::string bound_at;
        std::vector<std::string> warnings; // advise only
    };

    [[nodiscard]] std::expected<OrgAssignResult, Error> assign_session_to_org_node(ToolDeps& deps, const OrgAssignRequest& request);
} // namespace kaarne::Mcp
