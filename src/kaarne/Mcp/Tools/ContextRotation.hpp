// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// daemon-driven context checkpointing.
//
// WHY: a turn at ~900K tokens of context costs ~6x a turn at ~150K;
// leads (Chief/Overseer) mostly observe and do not
// need the whole history. Kaarne never builds the model context itself (the
// harness's --resume replays its own .jsonl) and an agent cannot compact
// itself, so the lever is the daemon.
//
// POLICY (per roster profile, v84 -- AgentProfileStore.hpp):
//   context_mode             off | rotate | compact   (default off)
//   context_threshold_tokens default 300000
//   kCapabilityContextObserver  capability bit: an observer role
// A RUNNING session whose profile mode is not off and whose recorded context
// (agent_session.usage_context_tokens) is above the threshold is acted on at
// the next SAFE POINT (evaluate_safe_point below):
//   rotate  -> the daemon asks for a handoff note (handoff_instruction_text),
//              waits for the session's own orchestrator report, then stops it
//              (never cascading to its children) and launches a successor with
//              the same role/worktree/origin/parent/briefRef and a brief =
//              handoff note + orchestrator summary + open tasks + live
//              children (assemble_successor_brief). Running children are
//              re-parented to the successor; predecessor --rotated_to-->
//              successor; a boundary event on both transcripts.
//   compact -> the daemon writes `/compact <keep instructions>` to the idle
//              session's stdin (compact_instruction_text); the harness emits
//              system/compact_boundary (Storage/CompactBoundary.hpp) and
//              UsageIngest resets the recorded context to post_tokens. Still
//              over the threshold afterwards (or no boundary within the
//              timeout) -> falls back to rotate at the next safe point.
// A STOPPED session over its threshold is rotated instead of --resume'd when
// something sends to it (orchestrator send; POST .../resume unless the caller
// passes resumeAnyway) -- resume-or-rotate. The predecessor's transcript is
// never touched beyond the appended boundary event.
//
// This header holds the PURE half (no Storage, no registry, no clock of its
// own) so every decision is unit-testable; the driver that gathers inputs and
// acts lives in ToolsOrchestrator.cpp (run_context_rotation_pass /
// rotate_session), called from Server's existing transcript-drain thread.

#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/ToolCallStore.hpp" // ToolCallRow for new_work_since_report

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    struct ToolDeps;
} // namespace kaarne::Mcp

namespace kaarne::Storage
{
    struct OrgChartRunCaps;
} // namespace kaarne::Storage

namespace kaarne::Mcp::Tools
{
    enum class ContextMode
    {
        Off,
        Rotate,
        Compact,
    };

    struct ContextPolicy
    {
        ContextMode mode = ContextMode::Off;
        std::int64_t threshold_tokens = Storage::kDefaultContextThresholdTokens;
        bool observer = false;
    };

    [[nodiscard]] ContextMode parse_context_mode(std::string_view mode);
    [[nodiscard]] ContextPolicy context_policy_from_profile(const Storage::AgentProfileRow& profile);
    [[nodiscard]] ContextPolicy context_policy_from_fields(
        std::string_view mode, std::int64_t threshold_tokens, std::int64_t capability_flags);

    // Strictly greater: a session sitting exactly AT its threshold is fine.
    [[nodiscard]] bool over_context_threshold(std::int64_t context_tokens, const ContextPolicy& policy);

    // What the rotation pass is about to do at this safe point -- a compact
    // must reach the harness's stdin as a real user message, which only
    // happens when the session is idle between turns (a message to a session
    // parked inside orchestrator(action="wait") is handed to that wait as
    // tool output instead, AgentSessionRegistry::enter_wait).
    enum class ContextAction
    {
        Rotate,
        Compact,
        RunEnd, // A bounded run ending in a sleep, whatever the context mode says
    };

    // Every signal the safe-point rule reads, gathered by the driver.
    struct SafePointInputs
    {
        bool live = false;                  // a live process in the registry
        bool idle_between_turns = false;    // AgentSessionRegistry::needs_input
        bool parked_in_wait = false;        // AgentSessionRegistry::wait_status has a value
        std::size_t queued_follow_ups = 0;  // AgentSessionRegistry::peek_queue size
        std::size_t active_build_jobs = 0;  // its own queued|running build jobs
        std::size_t unacked_inbound = 0;    // Storage::list_unacked_inbound
        std::size_t children_mid_gate = 0;  // running children with a running test/all job
        bool reported_since_last_turn = false; // task boundary: report_seq > 0 and it is idle
        // Its newest tool_call row is
        // still open (Storage::tool_call_in_flight, and no later call has
        // started since -- a row a daemon restart left open forever is
        // history, not a call in flight). Read by gather_merge_exposure.
        std::size_t in_flight_tool_calls = 0;
        // Gate attestations
        // are per session id, so a successor holds none of its predecessor's
        // (gather_merge_exposure below). "Unmerged" = the attested commit is
        // not an ancestor of the primary checkout's HEAD; a commit whose
        // state could not be determined counts as unmerged (fail closed).
        std::size_t unmerged_branch_attestations = 0; // own attestations on its CURRENT branch (reachable from its worktree HEAD), unmerged
        std::size_t unmerged_attestations = 0;        // any own attestation, unmerged
        bool primary_merge_capable = false;           // its role holds kRoleCapPrimaryMergeFfGated (RoleCapabilities.hpp)
        bool holds_gate_lock = false;      // the machine-wide gate lock is this session's
        bool merge_in_progress = false;    // MERGE_HEAD in its checkout (or, for a primary-merge role, the primary's)
        bool past_rotation_ceiling = false; // kRotationCeilingTokens / kRotationCeilingOverMs reached (driver)
    };

    struct SafePointVerdict
    {
        bool safe = false;
        std::string reason; // why not (empty when safe) -- surfaced in logs/tests
    };

    // The safe-point rule:
    //   live, AND
    //   at rest -- idle between turns, OR (observer AND rotate) parked inside
    //     orchestrator wait (a lead's steady state; the instruction then
    //     arrives as the wait's reason="message"), AND
    //   when at rest between turns: no in-flight tool call
    //     (the wait path is itself a tool call, so it is exempt), AND
    //   no build job of its own queued/running (never mid-gate), AND
    //   it does not hold the gate lock and has no git merge in progress (any
    //     role, past the ceiling too), AND
    //   no unacked inbound message and no queued follow-up -- an observer's
    //     rotation past the ceiling gives way on these two: the pending messages
    //     ride to the successor (assemble_successor_brief), AND
    //   no running child mid-gate (a running test/all job) -- non-observers and
    //     compacts only: an observer's children keep running and re-parent to
    //     its successor, AND
    //   no green gate attestation of its own for a branch not yet merged
    //     (any role: its current branch's attested commit is not in the
    //     primary HEAD), AND
    //   no merge pending for a primary-merge role (a Verifier holding ANY
    //     own attestation not yet in the primary HEAD -- it may merge any
    //     sha it attested, its successor none), AND
    //   for a ROTATE: observer OR a task boundary (non-observers: reported
    //     and idle -- an Implementer is only ever rotated between tasks).
    //   A SLEEP reads like a rotate, wait included, and does not
    //   need a context mode: the run caps are their own switch.
    //   A COMPACT needs no task boundary (it compacts in place):
    //     the session keeps its process, worktree, build dir and attestations, so any
    //     turn boundary passing every exclusion above is a safe point; a
    //     failed exclusion defers it to the next pass/turn boundary.
    [[nodiscard]] SafePointVerdict evaluate_safe_point(
        const SafePointInputs& inputs, const ContextPolicy& policy, ContextAction action);

    // Over its threshold AND at this many tokens, or this
    // long past the threshold, messages stop holding an observer's rotation back.
    // A profile whose own threshold is at or above the token figure is past it as
    // soon as it is over its threshold.
    inline constexpr std::int64_t kRotationCeilingTokens = 300000;
    inline constexpr std::int64_t kRotationCeilingOverMs = 60LL * 60 * 1000;
    [[nodiscard]] inline bool past_rotation_ceiling(std::int64_t context_tokens, std::int64_t over_threshold_ms)
    {
        return context_tokens >= kRotationCeilingTokens || over_threshold_ms >= kRotationCeilingOverMs;
    }

    // A second approval on top of the
    // (mechanical) safe point: is there work left for a context action to
    // serve? A non-observer whose latest report closed its work (done/
    // blocked/failed) and that has done no new work since is DORMANT: a
    // /compact (or the compact-exhausted rotate) now only burns tokens and
    // makes a finished worker look busy: the parent's handoff then finds it
    // busy and interrupts the /compact, and it is compacted a second time.
    // Observers are not judged by this (they rotate through the handoff
    // flow). "New work" is never a queued message (that is an exclusion of
    // its own): it is a tool call the session made after its report's own
    // call, other than coordination calls -- so a parent FYI answered with an
    // ack or plain text keeps it dormant, a follow-up it actually works on
    // reopens it, and the next safe turn boundary may compact.
    [[nodiscard]] bool is_terminal_report_outcome(std::string_view outcome);
    // Kaarne's own coordination tools (report/ack/wait/send, work notes,
    // session) and the harness's schema loader: answering a message with
    // these is not new work.
    [[nodiscard]] bool is_coordination_tool_call(std::string_view tool_name);
    // `newest_first`: the session's newest tool_call rows (Storage::
    // tool_call_timeline, at most kPostReportToolCallWindow). The anchor is
    // the newest orchestrator call whose input names action "report" --
    // ids follow transcript order (rows are stamped at INGEST time, so
    // timestamps cannot order a call against the report), and a call made
    // before the report but ingested late still sorts before it. No anchor
    // in a FULL window = that much activity since: new work. No anchor
    // otherwise (a report filed without a tool_call row, or not ingested
    // yet): any non-coordination row started strictly after `reported_at`.
    inline constexpr std::int64_t kPostReportToolCallWindow = 64;
    [[nodiscard]] bool new_work_since_report(const std::vector<Storage::ToolCallRow>& newest_first, std::string_view reported_at);
    inline constexpr std::string_view kDormantAfterReportReason = "completed report; awaiting new work";

    // STOP
    // orders and the two rules keyed on them.
    //
    // A STOP or redeploy notice is a message whose text holds the word STOP
    // in capitals (a token of its own: "STOP", "STOP:", "ALL STOP."; not
    // "STOPPED", not "stop"), the words "stop order" in any case, or
    // "redeploy" in any case. Lower-case "then stop" is an ordinary
    // instruction, not an order. A wrong positive only delivers a message (the
    // behaviour before the rule), never drops one. The dropped-message
    // rule's test only.
    [[nodiscard]] bool is_stop_or_redeploy_notice(std::string_view text);

    // The stop-order rule's test -- the REAL stop notice, recognised by its form: the
    // message BEGINS with the order. After leading whitespace and markdown /
    // bracket characters (* # > [ ( - ` _ and blanks), its first word is STOP
    // in capitals ("STOP", "STOP:", "STOP ORDER ...", "[STOP] ..."), or its
    // first word is "redeploy" in any case ("REDEPLOY: ...", "Redeploy at
    // 14:00 -- stay idle"). STOP or redeploy inside ordinary prose (a brief's
    // "if a schema is needed STOP and report", "after the redeploy, rerun")
    // is not an order: a wrong positive here holds compaction/rotation.
    [[nodiscard]] bool is_stop_order_notice(std::string_view text);

    // One transcript row's body -> the text of the message it echoes, when
    // the row is a kaarne_user_message written for a message from a lead or
    // a person (send, broadcast, the dashboard, a launch prompt). The daemon's
    // own echoes (author "kaarne", "kaarne-daemon", "kaarne-heartbeat": /compact
    // and handoff instructions, wake digests, interrupt markers) and every
    // harness line are nullopt. The daemon's authors are "kaarne" and
    // "kaarne-<what>" (the current spelling only).
    [[nodiscard]] std::optional<std::string> delivered_message_text(std::string_view body);

    // RULE (the STOP-report compaction hole): a session's latest
    // report was filed UNDER A STOP ORDER when the newest message delivered
    // to it at or before the report's own time (reported_at; same-second
    // stamps count as before) is a real stop notice (is_stop_order_notice).
    // Such a session gets no context action from the rotation pass -- no
    // /compact, no rotation, and its handoff report filed over the threshold starts no
    // rotation attempt -- for observers and non-observers alike, until it
    // does new work after that report (new_work_since_report, the same
    // escape the done rule has: a session told to resume and working again
    // is live). Otherwise a session that reported "STOPPED CLEAN" would be
    // compacted, or a handoff report under STOP would start a rotation,
    // while the stop is still pending.
    inline constexpr std::string_view kStoppedAfterReportReason = "reported under a stop order; awaiting the stop";
    // How far back the transcript is searched for that message: at most
    // this many rows, newest first, in windows of kStopOrderWindowRows. Not
    // found inside = not under a stop order (the behaviour before).
    inline constexpr std::int64_t kStopOrderWindowRows = 64;
    inline constexpr std::int64_t kStopOrderMaxRows = 512;

    // RULE (the dropped-message rule): a lead's `orchestrator send` to
    // a session whose NEWEST session_report row has a final outcome (done /
    // blocked / failed -- is_terminal_report_outcome) is not delivered. The
    // newest ROW, not agent_session.report_outcome: a sleeper's sleep note is
    // a `handoff` row that does not touch the session row, and a sleeper is
    // not a finished session. Delivered as before when any of these holds:
    // the sender is not an agent session (the user / operator); the text is a
    // STOP or redeploy notice; the session asked for a ruling (its final
    // report lists openQuestions, it has an open question of its own, or it
    // wrote to this lead and the lead has not acknowledged that yet); the lead
    // marked the send `followUp: true`. No report, or a newest report of any
    // other outcome (progress, handoff): delivered as before.
    // Two more cases: a Chief interrupt
    // (send interrupt=true from a caller with lineage reach, or the operator);
    // and a target ALIVE since that report (activity_since_report, or a
    // message delivered to it after the report) -- so a session revived by a
    // followUp send keeps getting plain sends while it works.
    struct SendDropInputs
    {
        bool sender_is_agent_session = false;
        bool follow_up = false;
        bool stop_notice = false;
        bool chief_interrupt = false;
        std::optional<std::string> newest_report_outcome; // nullopt = never reported
        bool active_since_report = false;
        bool asked_for_ruling = false;
    };
    // true = drop. `active_since_report` and `asked_for_ruling` are the inputs
    // the caller may leave false until needed (they cost Storage reads): see
    // send_drop_needs_evidence_check.
    [[nodiscard]] bool send_should_drop(const SendDropInputs& inputs);
    // true = every cheap input already says drop, so the evidence (activity
    // since the report, a ruling the session asked for) decides.
    [[nodiscard]] bool send_drop_needs_evidence_check(const SendDropInputs& inputs);
    // The "alive" half, on tool calls. `newest_first`: the target's
    // newest tool_call rows (at most kPostReportToolCallWindow). Any call
    // after the newest orchestrator `report` call counts -- coordination calls
    // included (a Verifier waiting for its next brief after a done report is
    // alive). Ids order the rows (ingest stamps cannot order a call against the
    // report). No report call in a FULL window = that much activity: alive. No
    // report call in a short window: a call started strictly after
    // `reported_at`.
    [[nodiscard]] bool activity_since_report(const std::vector<Storage::ToolCallRow>& newest_first, std::string_view reported_at);
    // The send reply's text for a dropped message: names the session, the
    // outcome and its time, and how to override.
    [[nodiscard]] std::string send_dropped_text(std::string_view session_id, std::string_view outcome, std::string_view reported_at);

    // At most this many of a session's newest attestations are checked
    // against git per pass; a session holding more counts as unmerged.
    inline constexpr int kMergeExposureMaxAttestations = 16;

    // Driver half of the attestation rule (not pure: Storage + git), called
    // from ToolsOrchestrator.cpp's gather_safe_point_inputs on the drain
    // thread with dispatch_mutex held (deps.dispatch_mutex_held_by_caller):
    // reads the session row and its attestations from deps.db under that
    // lock, then runs git (`merge-base --is-ancestor` against the primary
    // checkout's HEAD -- resolve_canonical_repo_root of the session's
    // working dir -- and against its own worktree HEAD) with the lock
    // released (UnlockForSlowIo). No git at all for a session holding no
    // attestation. Fills unmerged_branch_attestations, unmerged_attestations
    // and primary_merge_capable; any failure fails closed (counts as
    // unmerged). It also fills in_flight_tool_calls (a
    // Storage read under the same lock, before any git; a failed read counts
    // as in flight) -- this is the one ContextRotation.cpp hook the driver's
    // gather_safe_point_inputs calls; the read belongs there once
    // ToolsOrchestrator.cpp can take it.
    void gather_merge_exposure(ToolDeps& deps, const std::string& session_id, SafePointInputs& inputs);

    struct OpenTaskLine
    {
        std::string task_id;
        std::string status;
        std::string title;
    };

    struct LiveChildLine
    {
        std::string session_id;
        std::string role;
        std::string title;
        // What the wake digest adds per child ("" = left out, the
        // successor brief's lines stay exactly as they were).
        std::string state;
        std::string last_report;      // one line: outcome + clipped summary
        std::string last_attestation; // one line: scope + short sha
    };

    // A message the predecessor had not acted on
    // when it was stopped (queued for its next turn, or delivered but never
    // acknowledged). It rides to the successor in its first message.
    struct PendingMessageLine
    {
        std::string from;
        std::string text;
        std::string thread_id;
        std::size_t attachments = 0;
    };

    // One unread channel @mention of
    // the lineage (Storage::list_unread_channel_mentions).
    struct UnreadMentionLine
    {
        std::string channel_id;
        std::string channel_name;
        std::int64_t post_id = 0;
    };

    struct SuccessorBriefInputs
    {
        std::string predecessor_session_id;
        std::string role;
        std::int64_t context_tokens = 0;
        std::int64_t threshold_tokens = 0;
        std::string trigger; // "threshold" | "send" | "resume" | "manual"
        std::string origin_kind;
        std::string origin_id;
        std::string handoff_note;    // the predecessor's handoff report summary ("" = none)
        bool handoff_synthetic = false; // The daemon wrote `handoff_note` (synthetic_handoff_note); the brief says so
        std::vector<PendingMessageLine> pending_messages;
        std::string summary_text;    // orchestrator(action="summary") text for the predecessor
        std::vector<OpenTaskLine> open_tasks;
        std::vector<LiveChildLine> live_children; // re-parented to the successor
        std::optional<std::string> brief_ref;     // the standing rules, expanded by launch
        // The lineage's OPEN Inbox
        // thread ids -- the successor continues them (session(action=
        // "message", to="user", thread=<id>)) instead of opening new ones.
        std::vector<std::string> open_thread_ids;
        // The lineage's UNREAD channel mentions (oldest
        // first) -- listed next to the open threads; a mention made while
        // no iteration was live (delivery 'no_live_session') reaches the
        // successor this way.
        std::vector<UnreadMentionLine> unread_mentions;
    };

    // Hard caps so a successor's first message stays small (the whole point
    // is a small context): the summary and the handoff note are clipped,
    // open tasks and children are capped by count.
    inline constexpr std::size_t kSuccessorBriefMaxHandoffBytes = 4096;
    inline constexpr std::size_t kSuccessorBriefMaxSummaryBytes = 6144;
    inline constexpr std::size_t kSuccessorBriefMaxTasks = 30;
    inline constexpr std::size_t kSuccessorBriefMaxChildren = 16;
    inline constexpr std::size_t kSuccessorBriefMaxThreads = 20;
    inline constexpr std::size_t kSuccessorBriefMaxMentions = 20;
    inline constexpr std::size_t kSuccessorBriefMaxPendingMessages = 10;
    inline constexpr std::size_t kSuccessorBriefMaxPendingMessageBytes = 1024;

    // The predecessor lineage's unread channel mentions,
    // at most kSuccessorBriefMaxMentions + 1 (one more = "there are more").
    // Storage read on deps.db under the caller's dispatch lock, like the
    // other successor-brief gathers; a failure is an empty list.
    [[nodiscard]] std::vector<UnreadMentionLine> gather_unread_channel_mentions(ToolDeps& deps, const std::string& session_id);

    [[nodiscard]] std::string assemble_successor_brief(const SuccessorBriefInputs& inputs);

    // ---- the bounded run -------------------------------------------------------
    //
    // A lead's run ends when it sleeps, exits, or hits a cap: its chart node's run{}
    // where that states one, else its profile's. Past a cap, or idle that
    // long, the daemon asks at the next safe point for the handoff note exactly
    // as a rotation does, then the session SLEEPS (its own stop) instead of
    // getting a successor. Its children are never touched. Leads only:
    // Storage::list_bounded_run_candidates has why.
    struct RunCaps
    {
        std::int64_t max_turns = 0;          // 0 = off, each of them
        std::int64_t max_minutes = 0;
        std::int64_t max_tokens_w = 0;
        std::int64_t idle_sleep_minutes = 0;
    };

    // Each value the node states wins, an
    // explicit 0 included (off, whatever the profile says); each one it does not
    // state is the profile's. run{} has no idle cap, so that is always the profile's.
    // `node_run` nullptr = no node, or a node with no run{}.
    [[nodiscard]] RunCaps run_caps_for(const Storage::BoundedRunCandidate& candidate, const Storage::OrgChartRunCaps* node_run = nullptr);

    // The house weighting: in + 2*cache_create + 0.1*cache_read + 5*out.
    [[nodiscard]] std::int64_t weighted_tokens(std::int64_t input, std::int64_t cache_creation, std::int64_t cache_read, std::int64_t output);

    // What this run has used; every counter starts at the run's start.
    struct RunProgress
    {
        std::int64_t turns = 0;
        std::int64_t elapsed_ms = 0;
        std::int64_t tokens_w = 0;
        std::optional<std::int64_t> idle_ms; // nullopt = not at rest between turns (a wait is not idle)
    };

    enum class RunEndTrigger
    {
        RunCap,
        Idle,
    };

    [[nodiscard]] std::string_view run_end_trigger_name(RunEndTrigger trigger);

    // Strictly past a cap (exactly at it is fine, like the context threshold);
    // idle counts once it has lasted the full idle_sleep_minutes. A cap beats idle
    // when both hold, so the reason given is the one that bounds the run.
    [[nodiscard]] std::optional<RunEndTrigger> run_end_trigger(const RunProgress& progress, const RunCaps& caps);

    // The one clause the handoff instruction and the transcript note both carry.
    [[nodiscard]] std::string run_end_reason(RunEndTrigger trigger, const RunProgress& progress, const RunCaps& caps);

    // The message the daemon queues to a lead whose run is ending. An Idle ask also
    // offers a wait as the answer; a run-cap
    // ask does not: a cap ends the run of a waiter too.
    [[nodiscard]] std::string run_end_instruction_text(
        RunEndTrigger trigger, std::string_view reason, std::string_view origin_kind, std::string_view origin_id);

    // The note the daemon files for a lead that never answered: the digest of its
    // next wake reads the latest report, and an older note would read as current.
    [[nodiscard]] std::string run_end_daemon_note(std::string_view reason);

    // ---- the wake --------------------------------------------------------------
    //
    // A sleeping lead with ready events is woken on the daemon's tick, in one of
    // two forms. RESUME replays its context at cache-read prices, so it is only
    // ever chosen while that cache is certainly still there; anywhere else the
    // replay is a cold rebuild and the
    // wake is a SUCCESSOR with a small digest instead. The decision is taken on
    // EVERY attempt, never remembered: a retry may have left the TTL.
    enum class WakeForm
    {
        Resume,
        Successor,
    };

    [[nodiscard]] std::string_view wake_form_name(WakeForm form);

    // The cache must still be there when the model call arrives, not merely when
    // the daemon decides: a spawn and the harness's start take time.
    inline constexpr std::int64_t kWakeResumeTtlMarginSeconds = 60;

    struct WakeFormInputs
    {
        // Since the newest successful turn ended; nullopt = unknown, which is
        // never read as "recent".
        std::optional<std::int64_t> seconds_since_last_turn;
        std::int64_t cache_ttl_seconds = 0;
        std::int64_t context_tokens = 0;
        std::int64_t threshold_tokens = 0; // <= 0 = the profile default
        bool has_external_session = false; // the harness's own id: nothing to --resume without it
    };

    // Resume only when ALL hold: the turn time is known, it ended more than the
    // margin inside the TTL, the context is at or under the threshold, and there
    // is a harness session to resume. Everything else: Successor.
    [[nodiscard]] WakeForm wake_form(const WakeFormInputs& inputs);

    // The chart allows no successor. Resume is
    // then the only wake there is, so the TTL no longer decides: a cold rebuild costs
    // less than a lead that cannot wake. It still needs a harness session to resume,
    // and a context at or under the threshold (past it the rotation it is owed is the
    // refused one, so it stays asleep and its events stay ready).
    [[nodiscard]] bool wake_may_resume_without_successor(const WakeFormInputs& inputs);

    inline constexpr std::int64_t kDefaultWakeCoalesceSeconds = 20;
    // A burst may delay a wake by at most this many coalesce windows (never
    // less than a minute): a chatty subtree cannot starve its lead forever.
    inline constexpr std::int64_t kWakeCoalesceMaxHoldWindows = 5;
    inline constexpr std::int64_t kWakeMaxAttempts = 3;
    // A wake whose first turn has not started by then has failed. Generous: the
    // model call for a big resumed context is slow, and killing a healthy first
    // turn would cost more than a late retry.
    inline constexpr std::int64_t kWakeFirstTurnDeadlineMs = 5LL * 60 * 1000;
    // An idle child with nothing asked and nothing reported, this long.
    inline constexpr std::int64_t kChildStallSeconds = 300;

    // The wait after failed attempt `failed_attempt` (1-based); nullopt = that
    // was the last one (kWakeMaxAttempts): raise lead_no_wake.
    [[nodiscard]] inline std::optional<std::int64_t> wake_retry_delay_ms(std::int64_t failed_attempt)
    {
        constexpr std::array<std::int64_t, 2> kBackoffMs = {30LL * 1000, 2LL * 60 * 1000};
        if (failed_attempt < 1 || failed_attempt >= kWakeMaxAttempts)
        {
            return std::nullopt;
        }
        return kBackoffMs[static_cast<std::size_t>(failed_attempt - 1)];
    }

    struct WakeDueInputs
    {
        std::int64_t newest_event_age_seconds = 0; // the youngest row's updated_at
        std::int64_t oldest_event_age_seconds = 0; // the oldest row's created_at
        std::int64_t coalesce_seconds = kDefaultWakeCoalesceSeconds;
        bool backoff_running = false;  // some row's next_attempt_at is still ahead
        bool attempts_left = true;     // some row has had fewer than kWakeMaxAttempts
    };

    // Coalesces across the WHOLE lead, not per subject: three events inside the
    // window are one wake. Due once nothing arrived for a window, or the burst
    // has been held for the maximum. Never during a backoff, never with every row
    // out of attempts (a new event starts a new round).
    [[nodiscard]] bool wake_is_due(const WakeDueInputs& inputs);

    // The stored "YYYY-MM-DD HH:MM:SS" UTC shape (an ISO 'T' is read too; nullopt
    // for anything else), and back.
    [[nodiscard]] std::optional<std::int64_t> unix_from_stamp(std::string_view stamp);
    [[nodiscard]] std::string stamp_from_unix(std::int64_t unix_seconds);

    // One line of the digest's events section: every event about one subject.
    struct WakeEventLine
    {
        std::string subject_id;
        std::vector<std::string> kinds;
        std::int64_t count = 0;
        std::string payload; // the newest one-liner
        std::string first_at;
        std::string last_at;
    };

    struct OpenQuestionLine
    {
        std::string question_id;
        std::string title;
    };

    struct WakeMessageLine
    {
        std::string id;
        std::string from;
        std::string thread_id;
        std::string text;
    };

    struct WakeDigestInputs
    {
        std::string session_id; // who wakes (the predecessor when the form is a successor)
        std::string role;
        std::string node = "no chart"; // the chart node goes here
        std::string lineage_id;
        std::int64_t iteration = 1;
        WakeForm form = WakeForm::Successor;
        std::int64_t context_tokens = 0;
        std::int64_t threshold_tokens = 0;
        std::string origin_kind;
        std::string origin_id;
        std::string handoff_note;
        std::vector<WakeEventLine> events;
        std::vector<LiveChildLine> live_children;
        std::vector<OpenTaskLine> open_tasks;
        std::vector<OpenQuestionLine> open_questions;
        std::vector<WakeMessageLine> messages;
        std::vector<std::string> open_thread_ids;
        std::vector<UnreadMentionLine> unread_mentions;
        std::vector<std::string> budget_lines; // empty reads "no chart"
        std::optional<std::string> brief_ref;
    };

    // The sections in order, each held to its own budget (a
    // section over budget ends at a line with a "... N more" pointer) so no one
    // section can crowd out the rest. Never a transcript. Daemon-written, a map
    // and not evidence: it says so twice, first and last.
    inline constexpr std::size_t kWakeDigestMaxBytes = 12 * 1024;
    [[nodiscard]] std::string assemble_wake_digest(const WakeDigestInputs& inputs);

    // How many of `inputs.events` assemble_wake_digest shows in full. Only those
    // are stamped delivered; the rest stay undelivered and come back on a later
    // wake (the digest names how many).
    [[nodiscard]] std::size_t wake_digest_events_shown(const WakeDigestInputs& inputs);

    // The wake pass's memory. The durable half is on the wake_event rows
    // (attempts, next_attempt_at) and the session row; this holds only what a
    // daemon restart may lose: a wake in flight then simply reads as sleeping
    // again (its armed sleep request) with its rows still undelivered.
    struct WakeInFlight
    {
        WakeForm form = WakeForm::Successor;
        std::string woken_from; // the sleeper a successor replaced ("" for a resume)
        std::vector<std::int64_t> shown_event_ids;
        std::vector<std::int64_t> attempt_event_ids;
        std::int64_t transcript_baseline = 0;
        std::int64_t deadline_ms = 0;
        std::int64_t attempt = 1;
        std::string armed_sleep_request; // the sleep_requested_at this wake armed
    };

    struct WakeSchedulerState
    {
        std::unordered_map<std::string, WakeInFlight> in_flight;
        std::unordered_set<std::string> told_no_wake; // lead_no_wake raised, once per episode
        std::unordered_map<std::string, std::int64_t> child_idle_since_ms;
        std::unordered_set<std::string> child_stall_recorded;              // Once per episode
        // What this process already did for `budget_day`, so an idle tick
        // costs no write. The database's primary keys are what make it once.
        std::string budget_day;
        std::unordered_set<std::string> budget_warned;
        std::unordered_set<std::string> budget_told;
        // Test seams: the millisecond clock timeouts run on, the wall clock row
        // stamps are compared on, the two windows, and a forced refusal.
        std::function<std::int64_t()> now_ms_override;
        std::function<std::int64_t()> now_unix_override;
        std::optional<std::int64_t> coalesce_seconds_override;
        std::optional<std::int64_t> child_stall_seconds_override;
        std::function<std::optional<std::string>(const std::string& session_id)> before_wake_for_testing;
        // Runs where the wake has let go of the dispatch lock (after the recorded processes were stopped), just before
        // the row is read again: lets a test end or resume the sleeper "meanwhile".
        std::function<void(const std::string& session_id)> after_unlock_for_testing;

        [[nodiscard]] std::int64_t now_ms() const
        {
            if (now_ms_override)
            {
                return now_ms_override();
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        [[nodiscard]] std::int64_t now_unix() const
        {
            if (now_unix_override)
            {
                return now_unix_override();
            }
            return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
    };

    // What one wake pass did: tests and the drain thread's log read it.
    struct WakePassReport
    {
        struct Wake
        {
            std::string session_id; // the row that slept
            std::string woken_as;   // the same id, or its successor
            WakeForm form = WakeForm::Successor;
            std::int64_t attempt = 1;
            std::string digest;
        };
        std::vector<Wake> woken;
        std::vector<std::string> delivered;                     // first turn started: events stamped
        std::vector<std::pair<std::string, std::string>> retry; // (session, why): backoff running
        std::vector<std::string> gave_up;                       // lead_no_wake raised
        std::vector<std::string> child_stalls;                  // Event recorded for this child's lead
        std::vector<std::string> budget_warned;                 // Nodes that raised node_budget_warn in this pass
        std::vector<std::pair<std::string, std::string>> budget_refused; // (session, why): its wake held back
        std::vector<std::pair<std::string, std::string>> node_routed;    // (node, session): node-keyed rows re-addressed
    };

    // The highest-version `<name>@v<N>` in `known_refs` (numeric, so v10
    // beats v9), nullopt when there is none -- the fallback briefRef for a
    // worker-type successor whose predecessor recorded no brief.
    [[nodiscard]] std::optional<std::string> latest_brief_ref(const std::vector<std::string>& known_refs, std::string_view name);

    // The message the daemon queues to a session it is about to rotate.
    [[nodiscard]] std::string handoff_instruction_text(
        std::string_view origin_kind, std::string_view origin_id, std::int64_t context_tokens, std::int64_t threshold_tokens);

    // The handoff the daemon writes for a
    // forced rotation -- never mistaken for the predecessor's own words. The
    // orchestrator summary and the open board are the brief's own sections; this
    // says so and adds the latest report, if any ("" = none).
    [[nodiscard]] std::string synthetic_handoff_note(std::string_view latest_report_outcome, std::string_view latest_report_summary);

    // Does this checkout have a merge in progress? Reads the
    // checkout's own metadata (.git/MERGE_HEAD, or through a linked worktree's
    // `gitdir:` pointer); no git process. An unreadable pointer counts as no.
    [[nodiscard]] bool checkout_has_merge_head(const std::filesystem::path& checkout);

    // The stdin slash command for compact mode ("/compact <keep>").
    [[nodiscard]] std::string compact_instruction_text();

    // Transcript boundary events (one NDJSON line each, "\n"-terminated),
    // Kaarne-native types the dashboard renders as markers
    // (web/views/orchestratorTranscript.js):
    //   kaarne_context_rotated         on the predecessor: "rotated here"
    //   kaarne_context_rotated_from    on the successor:   "continues <pred>"
    //   kaarne_context_note            a rotation/compaction step the user
    //                                 should see (requested, abandoned, ...)
    [[nodiscard]] std::string rotation_boundary_event(
        std::string_view successor_session_id, std::int64_t context_tokens, std::string_view trigger);
    [[nodiscard]] std::string rotation_origin_event(std::string_view predecessor_session_id, std::int64_t context_tokens);
    [[nodiscard]] std::string context_note_event(std::string_view phase, std::string_view text, std::int64_t context_tokens);

    // A kaarne_context_note for one step of
    // a /compact (phase compact_requested | compact_deferred | compact_done |
    // compact_insufficient | compact_timeout) that ALSO carries the structured
    // numbers `orchestrator get` derives `lastCompaction` from (no schema
    // column: the transcript note IS the persisted record). preTokens is
    // always set; postTokens/thresholdTokens/reason are written only when
    // >= 0 / non-empty. contextTokens mirrors postTokens when known, else
    // preTokens (so the plain note renderer shows a sane number).
    [[nodiscard]] std::string compact_note_event(
        std::string_view phase, std::string_view text, std::int64_t pre_tokens, std::int64_t post_tokens, std::int64_t threshold_tokens,
        std::string_view reason);

    // ---- the per-session state machine (driver-owned, one thread) ----
    //
    // A rotation is a tracked
    // ATTEMPT. The record lives on the session row (Storage::
    // RotationAttemptUpdate, v104: rotation_state requested ->
    // awaiting_report -> launching -> done | failed, rotation_attempts,
    // rotation_last_error, rotation_last_attempt_at, rotation_next_attempt_at,
    // rotation_report_seq); the timers below live here, on the injectable
    // clock. A failed attempt k (1-based) is retried after
    // kRotationBackoffMs[k-1] (30 s, 2 min, 10 min) -- at most
    // kRotationMaxRetries retries, then the daemon GIVES UP: the row says
    // failed with no next attempt (rotationFailed), the session is told
    // (rotation_failed_message) and a lead gets an operator warning in
    // server.log. A handoff report the session files itself (report_seq past
    // rotation_report_seq) while over its threshold with no successor is a
    // fresh attempt at any time -- also after a give-up.
    //
    // Before any attempt, a deferral is
    // on the row too (`deferred`, the reason, its stamp); a user's force-rotate
    // is `manual_requested` / `manual_deferred` until its launch (AwaitReport with
    // RotationEntry::manual: no report needed), `done_synthetic` when the daemon
    // wrote the handoff.
    enum class RotationPhase
    {
        AwaitReport,  // handoff instruction sent (or a handoff report seen); waiting for report_seq to move / rest
        AwaitCompact, // /compact sent; waiting for the context to drop
        Backoff,      // an attempt failed; the next one is due at `until_ms`
    };

    struct RotationEntry
    {
        RotationPhase phase = RotationPhase::AwaitReport;
        std::int64_t since_ms = 0;
        std::int64_t until_ms = 0; // timeout (Await*) or the retry time (Backoff)
        std::int64_t baseline_report_seq = 0;
        std::int64_t context_tokens_at_request = 0;
        bool compact_attempted = false; // a compact already ran once for this session: rotate next
        std::int64_t attempt = 0;       // 1-based attempt number within the current round (rotation only)
        bool observer = false;          // a lead (kCapabilityContextObserver): a give-up warns the operator
        bool manual = false;            // A user's force-rotate (no threshold check; trigger "manual")
        // What was pending when messages stopped
        // holding this attempt back. A snapshot, because the session's own report
        // acknowledges its inbound rows: without it they would vanish on the way.
        std::vector<PendingMessageLine> pending_messages;
    };

    inline constexpr std::int64_t kHandoffReportTimeoutMs = 20LL * 60 * 1000;
    inline constexpr std::int64_t kCompactTimeoutMs = 15LL * 60 * 1000;
    inline constexpr std::array<std::int64_t, 3> kRotationBackoffMs = {30LL * 1000, 2LL * 60 * 1000, 10LL * 60 * 1000};
    inline constexpr std::int64_t kRotationMaxRetries = static_cast<std::int64_t>(kRotationBackoffMs.size());
    // A successor launch that returns later than this after the attempt
    // entered `launching` has failed: it is never linked and never stops the
    // predecessor (the late successor is stopped instead).
    inline constexpr std::int64_t kRotationLaunchDeadlineMs = 120LL * 1000;
    // A forced rotation goes at the session's next rest (idle, or
    // parked in a wait); one that never comes to rest within this is rotated
    // anyway -- a wedged session is exactly why a user forces one.
    inline constexpr std::int64_t kForceRotateRestGraceMs = 5LL * 60 * 1000;

    // The wait before retrying after failed attempt `failed_attempt`
    // (1-based); nullopt = no retry left -- give up.
    [[nodiscard]] inline std::optional<std::int64_t> rotation_retry_delay_ms(std::int64_t failed_attempt)
    {
        if (failed_attempt < 1 || failed_attempt > kRotationMaxRetries)
        {
            return std::nullopt;
        }
        return kRotationBackoffMs[static_cast<std::size_t>(failed_attempt - 1)];
    }

    // Whether `text` is one of the daemon's own context-rotation instructions (the
    // handoff instruction, rotation_failed_message). The first word the writers print
    // is the only one read; a text under any other first word is an ordinary message.
    [[nodiscard]] inline bool is_rotation_instruction_text(std::string_view text)
    {
        return text.starts_with("KAARNE CONTEXT ROTATION");
    }

    // The message the daemon queues to a session whose rotation it gave up on.
    [[nodiscard]] inline std::string rotation_failed_message(std::string_view reason)
    {
        return "KAARNE CONTEXT ROTATION (daemon, not a human): rotation failed: " + std::string(reason) +
            "; keep working; send orchestrator report outcome=handoff again to retry.";
    }

    // The last "compact deferred" record written for a
    // session (so a 10 s tick that keeps hitting the same unsafe point does
    // not append a note and a log line every pass).
    struct CompactDeferral
    {
        std::string reason;
        std::int64_t written_at_ms = 0;
    };
    inline constexpr std::int64_t kCompactDeferralRewriteMs = 5LL * 60 * 1000;

    // One lead's current run. In memory on purpose: a daemon restart
    // starts the run over, which only ever gives a lead more time.
    struct BoundedRunEntry
    {
        std::weak_ptr<void> process; // a new process under this id (resume, respawn) is a new run
        std::int64_t started_ms = 0;
        std::int64_t usage_turns_at_start = 0;
        std::int64_t turn_count_at_start = 0;
        std::int64_t tokens_w_at_start = 0;
        std::int64_t last_activity = 0;          // any turn since the last pass ends an idle stretch
        std::optional<std::int64_t> idle_since_ms;
        bool asked = false;                      // the handoff instruction went out
        std::int64_t asked_until_ms = 0;         // past this the daemon arms the sleep itself
        std::int64_t asked_report_seq = 0;
        std::string reason;                      // run_end_reason, as asked
        // What caused the ask. Only an Idle ask is withdrawn by a wait.
        std::optional<RunEndTrigger> asked_trigger;
        // The newest tool_call id at the ask (nullopt = unreadable then): a wait call
        // past it answers an Idle ask even when it began and ended between two passes.
        std::optional<std::int64_t> asked_tool_call_id;
    };

    struct ContextRotationState
    {
        std::unordered_map<std::string, RotationEntry> sessions;
        std::unordered_map<std::string, CompactDeferral> compact_deferred;
        // The reason last recorded per session whose ROTATION
        // is deferred -- one row write and one log line per reason change,
        // never one per pass.
        std::unordered_map<std::string, std::string> rotation_deferred;
        // When this daemon first saw a session
        // over its threshold (a restart starts the clock again; the token figure
        // of the ceiling does not depend on it).
        std::unordered_map<std::string, std::int64_t> over_threshold_since_ms;
        // Sessions a compact already failed to bring under their threshold
        // (or timed out on): their next safe point rotates instead.
        std::unordered_set<std::string> compact_exhausted;
        // The report_seq last seen per candidate -- a handoff
        // report is a FRESH attempt only when it landed while this daemon
        // watched the session over its threshold (never an old report, never
        // one a launch already consumed; a restart starts from the current
        // value).
        std::unordered_map<std::string, std::int64_t> seen_report_seq;
        // Session -> (reported_at, was
        // that report filed under a stop order). The transcript walk behind
        // the answer runs once per report, not on every ~10 s pass while
        // the session is held (it reads chunk bodies under the dispatch lock).
        std::unordered_map<std::string, std::pair<std::string, bool>> stop_order_by_report;
        // Every lead with a run cap on, by session id.
        std::unordered_map<std::string, BoundedRunEntry> bounded_runs;
        // Test seam: the millisecond clock the timeouts are measured on.
        // Empty = steady_clock.
        std::function<std::int64_t()> now_ms_override;
        // Test seam: runs right before the pass's last
        // re-check ahead of queueing /compact or a handoff instruction --
        // where a report or message landing while the pass had the dispatch
        // lock released (merge-exposure git) becomes visible. Empty = none.
        std::function<void(const std::string& session_id)> before_context_action_for_testing;
        // Test seams: right before the successor launch of a
        // threshold rotation (a returned string FORCES that launch to fail
        // with it -- nothing is launched), and right after it returned (the
        // late-completion window: advance the clock, land a report).
        std::function<std::optional<std::string>(const std::string& predecessor_id)> before_successor_launch_for_testing;
        std::function<void(const std::string& predecessor_id, const std::string& successor_id)> after_successor_launch_for_testing;

        [[nodiscard]] std::int64_t now_ms() const
        {
            if (now_ms_override)
            {
                return now_ms_override();
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    };

    // What one rotation did (rotate_session in ToolsOrchestrator.cpp).
    struct ContextRotationOutcome
    {
        std::string successor_session_id;
        std::vector<std::string> reparented_children;
        bool predecessor_stopped = false;
        // true = nothing was launched --
        // the stopped predecessor already had a live rotated_to successor
        // and successor_session_id is the HEAD of that chain.
        bool already_rotated = false;
        std::vector<std::string> warnings; // best-effort steps that failed (links, stop) -- never silent
        std::int64_t context_tokens = 0;
        std::int64_t threshold_tokens = 0;
        std::optional<std::string> brief_ref;
        std::string brief; // the successor's first message as sent (before any briefRef expansion)
    };

    // What a user's force-rotate got.
    enum class ForceRotateOutcome
    {
        Accepted,       // recorded: the next pass rotates it at its next rest, with a synthetic handoff
        Deferred,       // recorded, but a blocker holds it (`reason`): it rotates once that clears
        InProgress,     // a successor launch is already under way: nothing to add
        AlreadyRotated, // `head` is the lineage's head: nothing was launched
        Refused,        // nothing recorded (`reason`): not running, no live process, profile cannot relaunch
    };

    struct ForceRotateResult
    {
        ForceRotateOutcome outcome = ForceRotateOutcome::Refused;
        std::string reason;
        std::string head;
    };

    // What one pass of the daemon's rotation driver did -- tests and the
    // drain thread's log read it.
    struct ContextRotationPassReport
    {
        std::vector<std::string> handoff_requested;
        std::vector<std::string> compact_requested;
        std::vector<std::pair<std::string, std::string>> rotated; // (predecessor, successor)
        std::vector<std::string> compacted;
        std::vector<std::string> abandoned; // every failed rotation attempt (refused, abandoned, launch failed, late, superseded)
        std::vector<std::pair<std::string, std::string>> deferred; // (session, why not safe yet)
        std::vector<std::string> gave_up;        // no retry left: rotationFailed, the session was told
        std::vector<std::string> handoff_reports; // a handoff report the session filed itself started a fresh attempt
        std::vector<std::pair<std::string, std::string>> already_rotated; // (predecessor, existing head): nothing launched
        std::vector<std::pair<std::string, std::string>> sleep_requested; // (session, run_cap | idle): the handoff was asked for
        std::vector<std::pair<std::string, std::string>> sleep_armed;     // (session, handoff_report | no_answer): the daemon armed its sleep
        std::vector<std::string> withdrawn; // An idle ask the lead answered by entering a wait; no sleep armed
    };
} // namespace kaarne::Mcp::Tools
