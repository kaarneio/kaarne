// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The flow engine:
// the daemon advances the engineering flow on the change row
//     implement -> verify -> lane_merge -> sweep -> merge -> landed
// sends "OK to merge <sha>" to the sweep Verifier, and
// wakes the flow's owner node on every exception.
//
// THE DAEMON NEVER MERGES. The attestation, the guard hooks and MergeAdmission
// stay the gate; the engine only moves the v136 flow columns of a change row,
// queues the OK message the prompts already require, and records wake events.
// That is a structural property, not a promise:
//   - the DECISION half (decide_flow) is a pure function of FlowFacts -- no
//     database, no git, no registry;
//   - the PASS (run_flow_pass) sees the world through exactly two seams: a
//     FlowFactsProvider (collect) and a FlowSink (write_steps / send_ok /
//     record_wakes). Neither has a verb that moves a ref;
//   - the live provider reads git only through read_only_lane_git, which
//     refuses every git verb outside a read allowlist (update-ref, merge,
//     commit, push, branch, reset, ... are refused before git runs).
// tests/flow_engine_test.cpp pins all three ("flow engine: ... seam").
//
// SHIPS DARK: run_flow_engine_tick does
// nothing -- no fact is read, no step written, nothing sent or woken -- unless
// the instance setting flow_engine_enabled is on (Storage/InstanceHarnessSettings,
// default off). With it on, a lane whose flow binding says daemonAdvances:false
// is only ever woken about ("would advance"), never advanced or sent for.
//
// STATE. The step is DERIVED from facts on every pass; the stored flow_step is
// the record (and the queue clock), flow_exception the dedupe of what someone
// was already woken about, flow_ok_sent_sha the at-most-once guard of the OK.
// So a pass repeated any number of times writes, sends and wakes nothing new.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/LaneRefs.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Mcp
{
    struct ToolDeps;
}

namespace kaarne::Mcp::Flow
{
    enum class Step
    {
        Implement,
        Verify,
        LaneMerge,
        Sweep,
        Merge,
        Landed,
    };
    [[nodiscard]] std::string_view step_name(Step step);
    [[nodiscard]] std::optional<Step> parse_step(std::string_view name);

    // Exception reasons (the first word of a flow_exception key).
    inline constexpr std::string_view kReasonRedGate = "red_gate";
    inline constexpr std::string_view kReasonOtherSha = "attestation_other_sha";
    inline constexpr std::string_view kReasonVerifierGone = "verifier_gone";
    inline constexpr std::string_view kReasonCasLost = "cas_lost";
    inline constexpr std::string_view kReasonRedSweep = "red_sweep";
    inline constexpr std::string_view kReasonTipMoved = "tip_moved";
    inline constexpr std::string_view kReasonTimeout = "timeout";
    inline constexpr std::string_view kReasonSendFailed = "ok_send_failed";
    inline constexpr std::string_view kReasonWouldAdvance = "would_advance";

    // The message sender recorded on the OK (MessageOrigin::from): the daemon.
    inline constexpr std::string_view kFlowSender = "kaarne-flow";

    // Seconds a step may sit before it is an exception. implement has none (a
    // child that never reports is the `child` / `report` producers' business).
    struct Timeouts
    {
        std::int64_t verify = 6 * 3600;
        std::int64_t lane_merge = 26 * 3600; // waits for the lane to be due (<= 1 day) as well
        std::int64_t sweep = 6 * 3600;
        std::int64_t merge = 4 * 3600;
    };

    // Who a wake is for: a session, a chart node, or the user (an Inbox thread).
    struct Target
    {
        std::string session_id;
        std::string node;
        std::int64_t chart_id = 0;
        bool user = false;
        std::int64_t workspace_id = 0; // the user's Inbox thread is keyed to it
        [[nodiscard]] bool empty() const { return session_id.empty() && node.empty() && !user; }
        [[nodiscard]] std::string label() const; // "session <id>" | "node <chart>/<node>" | "user" | "nobody"
    };

    // The flow a lane runs under: a chart's `flows[]` entry, or the shipped
    // default binding when no chart governs (owner = the lane's lead session,
    // merge exceptions = that lead's parent, else the user).
    struct Binding
    {
        bool daemon_advances = true;
        Target owner;            // every step exception (flow `at`, or exceptionsWake)
        Target merge_exceptions; // merge-step exceptions (the Chief node, else the user)
        std::string source;      // "default" | "chart <id> rev <n>"
    };

    struct AttestationFact
    {
        std::string attestation_id;
        std::string session_id;
        std::string sha;
        std::string scope; // full | lane | web
        std::string base_sha;
        bool by_verifier = false;
    };

    struct RedGateFact
    {
        std::string job_id;
        std::string sha;
        std::string session_id;
    };

    // One task's change on a lane.
    struct ItemFacts
    {
        std::string task_id;
        std::string change_id; // "" = no change row yet (nothing to write; wakes fold in the wake store only)
        // What the change row holds (v136).
        std::string stored_step;
        std::string stored_exception;
        std::string stored_ok_sent_sha;
        std::int64_t stored_step_at_unix = 0; // 0 = unknown
        // implement
        bool report_done = false;
        std::string report_sha;
        std::string implementer_session_id;
        // verify
        std::vector<AttestationFact> attestations; // this task's attestations, any sha
        std::vector<RedGateFact> red_gates;        // red gate jobs on report_sha
        std::string verifier_session_id;           // "" = none known
        bool verifier_live = true;
        // lane_merge
        bool lane_merged = false; // the lane ledger holds "lane_merge ... sha=<report_sha>"
        // landed
        bool primary_contains = false; // primary HEAD contains report_sha
    };

    struct LaneFacts
    {
        std::string lane;
        std::string repo_key; // the queue rule is per repository
        std::string tip;
        std::int64_t behind_main = 0; // main commits the lane tip lacks: main moved past the base
        bool due = false;             // <= 5 tasks / <= 1 day / lane_close requested
        std::optional<AttestationFact> tip_full; // scope=full on the tip by a Verifier
        std::vector<RedGateFact> tip_red;        // red full sweeps on the tip
        bool sweep_verifier_live = true;
        bool primary_contains_tip = false;
        Binding binding;
        std::vector<ItemFacts> items;
    };

    struct Facts
    {
        std::int64_t now_unix = 0;
        Timeouts timeouts;
        std::vector<LaneFacts> lanes;
    };

    // ---- the decision ----------------------------------------------------

    struct StepWrite
    {
        std::string change_id;
        std::string task_id;
        std::string lane;
        std::optional<Step> step;              // nullopt = leave the stored step
        std::string exception;                 // the new flow_exception ("" = clear)
        std::optional<std::string> ok_sent_sha; // set = record the OK for this tip
        std::int64_t at_unix = 0;              // the clock of a step change
    };

    struct Send
    {
        std::string session_id; // the sweep Verifier
        std::string sha;        // the lane tip
        std::string lane;
        std::string text;
        std::vector<std::string> change_ids; // the rows whose flow_ok_sent_sha carries it
    };

    struct Wake
    {
        Target target;
        std::string subject; // flow:<change|lane>:<step>:<reason>:<sha12>
        std::string payload; // one line, <= 200 bytes, names the step and the sha
        Step step = Step::Implement;
        std::string sha;
        std::string reason;
        std::string lane;
        std::string change_id;
    };

    struct Decision
    {
        std::vector<StepWrite> writes;
        std::vector<Send> sends;
        std::vector<Wake> wakes;
        std::vector<std::string> notes; // human-readable: waits, queue positions
    };

    // Pure. Every flow rule and the queue rule (one CLEAR at a
    // time, merge freeze while position 1 sweeps, base = primary HEAD unchanged).
    [[nodiscard]] Decision decide_flow(const Facts& facts);

    // ---- the two seams ---------------------------------------------------

    class FlowFactsProvider
    {
    public:
        virtual ~FlowFactsProvider() = default;
        [[nodiscard]] virtual std::expected<Facts, Error> collect(std::int64_t now_unix) = 0;
    };

    class FlowSink
    {
    public:
        virtual ~FlowSink() = default;
        [[nodiscard]] virtual std::expected<void, Error> write_steps(std::span<const StepWrite> writes) = 0;
        [[nodiscard]] virtual std::expected<void, Error> send_ok(const Send& send) = 0;
        [[nodiscard]] virtual std::expected<void, Error> record_wakes(std::span<const Wake> wakes) = 0;
    };

    struct PassReport
    {
        bool enabled = false;
        bool collected = false;
        Decision decision;
        std::size_t sent = 0;
        std::vector<std::string> errors;
    };

    // enabled false -> returns before collecting anything (dark). Otherwise:
    // collect, decide, write the step rows (the OK marks with them) -- and only
    // when that write succeeded, send each OK; a failed send is woken about
    // (ok_send_failed), never retried by a later pass. Then the wakes.
    [[nodiscard]] PassReport run_flow_pass(bool enabled, std::int64_t now_unix, FlowFactsProvider& provider, FlowSink& sink);

    // ---- the live half -----------------------------------------------------

    // A git runner that refuses every verb outside the read allowlist
    // (rev-parse, reflog, for-each-ref, merge-base, rev-list, log, show-ref,
    // cat-file, status) before `inner` runs, the first non-option argument
    // after the read-safe prefix deciding. The engine's only git.
    [[nodiscard]] LaneGitRunner read_only_lane_git(LaneGitRunner inner);
    [[nodiscard]] bool is_read_only_git_verb(std::string_view verb);

    // The DB halves of the live sink, each one transaction's worth (the live
    // sink runs them as write-queue jobs). Exposed so a test drives them
    // against a real database.
    [[nodiscard]] std::expected<void, Error> apply_flow_step_writes(Storage::Database& db, std::span<const StepWrite> writes);
    [[nodiscard]] std::expected<void, Error> record_flow_wakes(Storage::Database& db, std::span<const Wake> wakes);

    // "YYYY-MM-DDTHH:MM:SS[.fff]Z" or "YYYY-MM-DD HH:MM:SS" (UTC) -> unix
    // seconds; 0 when it does not parse. And back (ISO, ".000Z").
    [[nodiscard]] std::int64_t parse_utc_seconds(std::string_view text);
    [[nodiscard]] std::string format_utc_iso(std::int64_t unix_seconds);

    // The daemon tick's one call (Server.cpp): reads flow_engine_enabled; off ->
    // returns at once. On -> collects facts (DB under the caller's dispatch
    // mutex, git with it released), runs the pass through the live sink
    // (write-queue jobs, AgentSessionRegistry::queue_message from kFlowSender,
    // each with the dispatch mutex released) at most once per kTickSeconds.
    inline constexpr std::int64_t kTickSeconds = 30;
    PassReport run_flow_engine_tick(ToolDeps& deps);
} // namespace kaarne::Mcp::Flow
