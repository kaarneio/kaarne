// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    struct EndpointSpendToday
    {
        std::int64_t input_tokens{};
        std::int64_t output_tokens{};
        std::int64_t cache_read_tokens{};
        std::int64_t cache_creation_tokens{};
        [[nodiscard]] std::int64_t spent() const { return input_tokens + output_tokens; }
    };
    [[nodiscard]] std::expected<EndpointSpendToday, Error> endpoint_spend_today(Database& db, std::string_view endpoint_id);
    // Every endpoint's spend since 00:00 UTC in ONE grouped query (the list route's batch of the call above);
    // an endpoint with no session today is simply absent (read it as a zeroed EndpointSpendToday).
    [[nodiscard]] std::expected<std::unordered_map<std::string, EndpointSpendToday>, Error> endpoint_spend_today_all(Database& db);
    [[nodiscard]] std::string endpoint_daily_budget_refusal(std::string_view label, std::int64_t spent, std::int64_t budget);

    // See Schema.cpp's own comment on the
    // `agent_session` table for the full identity-scheme reasoning this
    // store implements. Mirrors JournalStore.hpp/WorkStore.hpp's exact
    // conventions: workspace-scoped, std::expected throughout, no silent
    // creates.
    //
    // session_id is a plain opaque string (same lower(hex(randomblob(16)))
    // shape as every other Kaarne entity id) — the Kaarne-native identity.
    // It never requires, and is never derived from, whichever harness ran
    // the session; `external_session_id` on AgentSessionRow is the
    // OPTIONAL cross-reference to that harness's own concept (e.g. Claude
    // Code's ${session_id}), attachable once known, not a dependency this
    // store's own identity leans on.
    //
    // Deliberately NOT a replacement for memory.kind='session' —
    // that table is untouched and stays the OTHER half of "sessions": a
    // hook-written breadcrumb of an external Claude-Code session, listed
    // read-only on the Orchestrator board. This store
    // is the half Kaarne itself spawns and supervises via AgentProcess
    // (Orchestrator/ProcessSupervisor.hpp) — full lifecycle, reachable
    // via the work graph.

    struct AgentSessionProvenance
    {
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> author_id; // CallContext::principal; nullopt = the operator
        std::optional<std::int64_t> repo_id;
        // v31 — the
        // RESOLVED working directory this session actually launched into
        // (post repo_id/home-dir/umbrella-repo fallback resolution, the
        // launch route's own final `working_dir` value). Empty = NULL:
        // only possible for a pre-v31 row that predates this column, or a
        // caller that genuinely never resolved one — never an expected
        // state for a NEW launch, since the route always has a concrete
        // directory by the time it calls this. repo_id alone can't stand
        // in for this: an explicit-workingDir launch has no repo_id at
        // all, and resume needs the exact original path, not a
        // re-resolution that could silently land somewhere else.
        std::string working_dir;
        // v37, renamed v38 —
        // the endpoint row this session is bound to for its WHOLE lifetime
        // (the endpoint+harness lock). Written once at birth,
        // never by resume_agent_session: generation knobs (model/
        // permission_mode/effort) may change per respawn, the binding may
        // not. Empty = NULL = launched with no endpoint override (ambient
        // subscription default).
        std::string endpoint_id;
        // Which of that endpoint's
        // credential rows this session authenticates AS WHOM with,
        // locked for the same lifetime as endpoint_id. Empty = NULL =
        // no explicit credential chosen (the legacy ambient/endpoint-
        // keyed-secret path resolve_endpoint_respawn already had before
        // this task).
        std::string credential_id;
        // Which agent_profile's
        // `role` NAME resolved this session's endpoint/model/effort/
        // permission_mode at launch, alongside endpoint_id/credential_id
        // above (same "written once at birth, never by resume" lifetime-
        // identity lock — a resumed session keeps whichever profile
        // launched it, even if that profile is later edited or deleted).
        // Empty = NULL = an ad-hoc/raw-args launch that named no role.
        std::string role;
        // The IMMUTABLE launch binding
        // resolved once by resolve_launch_binding (Mcp/LaunchBinding.hpp) and
        // written in the same INSERT. Empty policy_id = NULL = an ad-hoc
        // launch (role empty). `role` above keeps the variant LABEL.
        std::string policy_id;
        std::int64_t policy_revision = 0;
        std::string variant_id;
        std::int64_t variant_revision = 0;
        std::string selected_by; // RolePolicyStore.hpp kSelectedBy*
        // How a launch onto a METERED
        // endpoint was granted -- "admin" | "policy:<key>@<rev>" (Mcp
        // LaunchBinding::metered_grant). Empty = NULL = not metered. Written
        // once at birth, never by resume.
        std::string metered_grant;
        // v103: the repo this launch was
        // SCOPED to -- distinct from repo_id above (where it physically ran,
        // possibly the first-local-repo fallback; a: scope
        // != cwd). nullopt = NULL = workspace-only scope. create_agent_session
        // refuses a repo outside `workspace_id`. Written once at birth.
        std::optional<std::int64_t> scope_repo_id;
        // The chart this launch ran under.
        // nullopt org_chart_id = NULL = no chart governed it. org_node is a node
        // id of that revision or kOrgNodeUnassigned. org_chart_warnings is a JSON
        // array of strings ("" = NULL = none). Written once at birth: a chart
        // edit never rewrites a running session's binding.
        std::optional<std::int64_t> org_chart_id;
        std::int64_t org_chart_revision = 0;
        std::string org_node;
        std::string org_chart_warnings;
        // Who put the session on its node after its launch ("principal:<id>" |
        // "operator") and when (UTC). "" = NULL = bound at launch, or not bound. Written by
        // bind_agent_session_org_node, and by a rotation successor's INSERT, which carries its predecessor's.
        std::string org_bound_by;
        std::string org_bound_at;
    };

    // What org_node says about a launch the chart has no node for
    // (tagged and allowed, never refused).
    inline constexpr std::string_view kOrgNodeUnassigned = "unassigned";

    // The birth-provenance edge (the three-origin model: born
    // from a plan/task, from a question, or from nothing/ad-hoc),
    // expressed as a work_link the caller wants written ALONGSIDE the new
    // agent_session row — NOT a column on it. work_link already lists
    // "session" as an allowed target_kind (WorkStore.hpp's own comment),
    // so reuse beats a second linking mechanism: create_agent_session
    // writes owner_kind/owner_id -> target_kind="session"/target_id=the
    // new session_id, relation="spawned", through the existing
    // add_work_links (which already validates the owner exists).
    //
    // Empty owner_kind = ad-hoc: no origin link is written at all. That
    // is a first-class supported state, not a degraded one — the same
    // convention as task.plan_id IS NULL meaning a parentless todo.
    struct AgentSessionOrigin
    {
        std::string owner_kind; // "" (ad-hoc) | "plan" | "task" | "question"
        std::string owner_id;   // required (and validated to exist) when owner_kind is non-empty
    };

    // Born status is always 'running' — the same birth discipline as a
    // plan never being born done: create_agent_session is only ever
    // called once AgentProcess::spawn has already succeeded, so there is
    // no honest "born queued/exited" state in v0 (a shared-DB
    // launch-request queue is a separate
    // future table, not this one). `title`/`harness`/`runner`/
    // `external_session_id` are all optional metadata — empty = NULL.
    //
    // `origin.owner_kind` empty requires `origin.owner_id` empty too (and
    // vice versa) — refused otherwise rather than silently dropping one
    // half. A non-ad-hoc origin is validated to name a REAL plan/task/
    // question (add_work_links' own existing check) inside the SAME
    // transaction as the agent_session insert: either both land, or
    // neither does.
    // session_id is supplied by the CALLER, not minted here — it must be
    // the SAME id Orchestrator::AgentSessionRegistry::start() already
    // handed back for the live process this row records. The two
    // identity spaces (this store's own id generation, and the
    // registry's) were independent until Server::launch_agent_session
    // wiring reconciled them; this store no longer mints its own, so a
    // caller with no live registry entry to match (e.g. a future
    // shared-DB launch-request queue)
    // must generate one itself the same way (lower(hex(randomblob(16)))).
    // The launch settings actually passed to the harness's command line at
    // spawn (v30: the composer had no way to show what
    // a session was really running with). All optional — empty = NULL =
    // "flag omitted, the CLI's own default applied." Set at birth by
    // create_agent_session and fixed for that SAME process's lifetime
    // (build_claude_command_line runs once per spawn) — but resume_agent_
    // session (below) reuses this same shape to record a NEW process's
    // settings when the session is revived under its existing session_id,
    // so "never updated" no longer holds at the row level, only per-process.
    struct AgentSessionSpawnSettings
    {
        std::string model;
        std::string permission_mode;
        std::string effort;
        // Mirrors the launching agent_
        // profile's own enable_permission_prompts (or an explicit
        // `enablePermissionPrompts` launch/spawn override), threaded into
        // Orchestrator::build_claude_command_line's own `enable_permission_
        // prompts` parameter at spawn AND at resume -- same "recorded at
        // birth, reapplied at resume" lifetime as model/permission_mode/
        // effort above, not a locked-forever field like endpoint_id.
        bool enable_permission_prompts = false;
        // session-lifetime
        // instruction binding. Resume/respawn change model/effort but retain
        // these and recompute from them (never stack another copy).
        std::string instruction_mode = "replace"; // "replace" | "append"
        std::string launch_context;
        // The approval policy / sandbox a
        // Codex session runs with (CodexModels.hpp's resolved launch policy).
        // create_agent_session writes nullopt (and "") as NULL -- every Claude
        // launch; resume_agent_session leaves the stored value untouched for
        // nullopt and overwrites it otherwise (a codex respawn re-resolves the
        // policy and records what the new process runs with).
        std::optional<std::string> codex_approval_policy;
        std::optional<std::string> codex_sandbox;
        // The launch's
        // prompt-resolution snapshot, a JSON string built by the launch site
        // (Mcp) and stored verbatim -- Storage never parses it. Written once
        // by create_agent_session (nullopt / "" = NULL); resume_agent_session
        // never touches it (respawn/resume/rotation REUSE the snapshot).
        std::optional<std::string> prompt_resolution;
    };

    [[nodiscard]] std::expected<void, Error> create_agent_session(
        Database& db,
        std::string_view session_id,
        std::string_view title,               // empty = NULL
        std::string_view harness,              // empty = NULL
        std::string_view runner,               // empty = NULL ("local" is the caller's own v0 convention, not enforced here)
        std::string_view external_session_id,  // empty = NULL; attachable later too, see AgentSessionUpdate
        const AgentSessionOrigin& origin,
        const AgentSessionProvenance& provenance,
        const AgentSessionSpawnSettings& settings = {},
        // quick-chat tag, orthogonal to `origin` —
        // see kSchemaDdl's own comment on agent_session.is_quick.
        bool is_quick = false);

    // Fields to change; nullopt = untouched. Transition rules enforced
    // HERE (the schema's CHECK only closes the vocabulary):
    //  - `status` accepts "exited" or "killed" only — moving OUT of
    //    either, or setting "running" again, is refused: AgentProcess
    //    itself has no such transition (ProcessSupervisor.hpp's own
    //    ProcessStatus enum), so neither does its persisted record. Once
    //    a session is closed, `status` may not change again.
    //  - a 'sleeping' row is refused like a closed one unless the caller
    //    sets `from_sleeping`: only a deliberate end (a
    //    stop, a rotation of the sleeper) may close it. Every process-exit
    //    writer leaves the flag off, so the sleeper's own stop can never be
    //    recorded as an exit.
    //  - closing (status "exited"/"killed") stamps closed_at; `exit_code`
    //    is accepted whenever given, independent of whether this same
    //    call also closes the session (an exit code arriving in a
    //    separate, later call than the status flip is a race this store
    //    shouldn't referee).
    //  - `external_session_id` attaches the harness's own id once it
    //    becomes known post-spawn — set-once semantics: attaching when
    //    already empty succeeds, attaching the SAME value again is a
    //    no-op, attaching a DIFFERENT value than what's already there is
    //    refused (this is an attach, not a rename).
    struct AgentSessionUpdate
    {
        std::optional<std::string> status; // "exited" | "killed"
        std::optional<int> exit_code;
        std::optional<std::string> external_session_id;
        bool from_sleeping = false; // See above
        // This close is a rotation handing over to a successor,
        // not news for the lead, so no `child` wake event: otherwise every cold
        // wake of an Overseer would wake its Chief.
        bool no_child_wake = false;
    };
    [[nodiscard]] std::expected<void, Error> update_agent_session(
        Database& db, std::string_view session_id, const AgentSessionUpdate& update);

    // ---- orchestrator(action="sleep") --------
    //
    // True for a status that still owns its work: its worktree must survive,
    // its subtree is live for delete/purge purposes, a rotation of its lead
    // re-parents it. NOT the cap predicate: the instance caps count 'running'
    // alone (count_running_*), which is the whole point of sleeping.
    [[nodiscard]] constexpr bool agent_session_status_is_open(std::string_view status)
    {
        return status == "running" || status == "sleeping";
    }

    // Records the request: a running row gets sleep_requested_at (re-asking
    // refreshes it); any other status is refused by name. No status change.
    [[nodiscard]] std::expected<void, Error> request_agent_session_sleep(Database& db, std::string_view session_id);

    // Every running row with a request outstanding, oldest first: the daemon's
    // safe-point pass reads this.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_pending_sleep_sessions(Database& db);

    // running -> sleeping: stamps slept_at, clears sleep_requested_at, leaves
    // closed_at/exit_code alone and closes open tool_call rows (the call
    // cannot finish once the process is gone). Deliberately NOT an end of the
    // session: open threads stay open, no child wake event is recorded for its
    // lead. False (no write) when the row is not running.
    //
    // The same transaction retires what the lead already had its
    // chance at (Storage::retire_stale_wake_events, against its own sleep
    // request; no request recorded = nothing retired). `at_safe_point` = the
    // daemon's pass proved it at rest with an empty queue and nothing
    // unacknowledged (a process that merely died proved none of that).
    //
    // The same call keeps the lineage's wake tally
    // (kaarne_meta "<kWakeLineageMetaPrefix><lineage root>", no schema step): when
    // this awake period began with the daemon's wake (its `wake_started` transcript
    // note, a failed wake excluded), wakes + 1; when no tool call but `orchestrator
    // sleep` followed that wake, noopWakes + 1. Best effort: a tally failure is
    // logged and never holds the sleep.
    [[nodiscard]] std::expected<bool, Error> mark_agent_session_sleeping(
        Database& db, std::string_view session_id, bool at_safe_point = false);

    inline constexpr std::string_view kWakeLineageMetaPrefix = "wake.lineage.";

    // What the board shows per LINEAGE (keyed by the lineage root,
    // lineage_id or, for a session that never rotated, its own id). wakes /
    // noop_wakes: the tally above. daemon_handoffs: handoffs the daemon wrote for a
    // member, counted from their rows: a `handoff` report with no reporter session
    // and no author (the bounded-run note the daemon files when the session wrote
    // none) plus a member whose rotation ended done_synthetic (a forced rotation's
    // daemon-written note). A root with nothing to count maps to all zeros.
    struct LineageWakeCounts
    {
        std::int64_t wakes = 0;
        std::int64_t noop_wakes = 0;
        std::int64_t daemon_handoffs = 0;
    };
    [[nodiscard]] std::expected<std::unordered_map<std::string, LineageWakeCounts>, Error> lineage_wake_counts(
        Database& db, const std::vector<std::string>& lineage_roots);

    // Every sleeping row, longest asleep first: what the wake pass walks.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_sleeping_agent_sessions(Database& db);

    // Every running row's id: the stalled-child check walks these.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_running_agent_session_ids(Database& db);

    // Drops a request not yet acted on (the pass gave up waiting for it). A row
    // with none, or no longer running, is left alone. No status change.
    [[nodiscard]] std::expected<void, Error> cancel_agent_session_sleep(Database& db, std::string_view session_id);

    // The stop that followed mark_agent_session_sleeping failed, so a process
    // may still be alive: sleeping -> running with the request re-armed, for
    // the next pass to retry. False (no write) when the row is not sleeping.
    [[nodiscard]] std::expected<bool, Error> revert_agent_session_sleep(Database& db, std::string_view session_id);

    // The ONLY write path for agent_session.turn_count/tool_call_count/
    // files_touched/counters_synced_event_id, called from kaarne::Mcp::
    // sync_agent_session_counters (TranscriptCounters.cpp) at the end of
    // each incremental drain-tick scan. Deltas, not absolutes — a plain
    // `SET x = x + ?`, so two concurrent bumps (shouldn't happen under
    // this codebase's single dispatch_mutex_-serialized request model, but
    // this layer doesn't assume that) would still land correctly rather
    // than one clobbering the other's write. `new_file_paths` may contain
    // duplicates or paths already touched in an EARLIER call — each is
    // INSERT OR IGNORE'd into agent_session_touched_file, and
    // files_touched only advances by however many were genuinely new
    // (checked via SELECT changes(), the same "was this an insert or a
    // no-op" idiom PrincipalStore.cpp/RepoStore.cpp already use).
    // `synced_through_event_id` unconditionally SETs (not adds to)
    // counters_synced_event_id — the caller's own job to compute the
    // correct next cursor (TranscriptCounters.cpp's own header comment on
    // why it can rewind rather than only advance). A no-op (still success)
    // for an unknown session_id — same best-effort tier as the drain
    // path's other persistence calls, not worth failing an SSE tick over.
    //
    // `written_file_paths` names which
    // of the paths were WRITTEN (a Write/Edit/MultiEdit/NotebookEdit call, or a
    // Codex fileChange), not only read. Each touched row carries
    // agent_session_touched_file.written: 1 once any call wrote the path, 0 when
    // it was only read, NULL for a row drained before this step (not recorded).
    // A path first read and written later is raised to 1 (never lowered); the
    // files_touched counter is unaffected (it still counts distinct paths).
    [[nodiscard]] std::expected<void, Error> bump_agent_session_counters(
        Database& db, std::string_view session_id, std::int64_t turn_delta, std::int64_t tool_call_delta,
        const std::vector<std::string>& new_file_paths, std::int64_t synced_through_event_id,
        const std::vector<std::string>& written_file_paths = {});

    // The paths a session wrote (written = 1), path order, at most `limit`.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_agent_session_written_paths(
        Database& db, std::string_view session_id, std::size_t limit = 2000);

    // The ONLY write path for agent_session.os_pid.
    // Called by whichever layer actually has both a live AgentProcess and
    // a Storage::Database handle at once (see
    // AgentSessionRegistry::pid_for and AgentProcess::pid()'s own header
    // comments, added alongside this function) — meant to be called right
    // after AgentProcess::spawn succeeds, at the same call site that
    // already calls create_agent_session above (which is where this row's
    // status first becomes 'running'). A no-op (still success) for an
    // unknown session_id — same best-effort tier as
    // bump_agent_session_counters above: this is a recovery aid, not a
    // guarantee worth failing a launch over. Deliberately does NOT bump
    // updated_at, same reasoning as that function's own choice not to.
    [[nodiscard]] std::expected<void, Error> set_os_pid(Database& db, std::string_view session_id, std::int64_t pid);

    // v110 -- the agent host a session
    // runs under. Deliberately NOT part of AgentSessionRow /
    // kAgentSessionSelect: host_token is a secret (kept in
    // the row, never logged), so it is read only through
    // get_agent_session_host, by the code that connects to the host (the
    // adopt pass), and never reaches a list/get JSON row.
    // host_pid / host_start_time unset = the host has not answered READY yet
    // (the columns are written once before the host spawn, then again
    // after READY).
    struct AgentSessionHost
    {
        std::optional<std::int64_t> host_pid;
        std::optional<std::int64_t> host_start_time; // the Platform start token, stored as its int64 bit pattern
        std::string host_pipe;
        std::string host_token;
        std::int64_t host_acked_offset = 0;
    };

    // Writes all five host columns of `session_id`. true = a row matched,
    // false = no such row (yet) -- the fresh-launch caller retries until the
    // route's create_agent_session has run. Does not bump updated_at (same
    // tier as set_os_pid).
    [[nodiscard]] std::expected<bool, Error> set_agent_session_host(
        Database& db, std::string_view session_id, const AgentSessionHost& host);

    // Sets all five host columns back to NULL (a launch that failed after
    // the columns were written). true = a row matched.
    [[nodiscard]] std::expected<bool, Error> clear_agent_session_host(Database& db, std::string_view session_id);

    // nullopt = no such row, or a stdio row (host_pipe NULL).
    [[nodiscard]] std::expected<std::optional<AgentSessionHost>, Error> get_agent_session_host(
        Database& db, std::string_view session_id);

    // The startup adopt
    // pass's input: every `runner_id` row with status 'running', host_pipe and host_pid set (a host that answered
    // READY), oldest-updated first. Token included: the caller is the code that connects to the host.
    struct RunningHostSession
    {
        std::string session_id;
        AgentSessionHost host;
        std::optional<std::int64_t> os_pid;
    };
    [[nodiscard]] std::expected<std::vector<RunningHostSession>, Error> list_running_host_sessions(
        Database& db, std::string_view runner_id);

    // `kaarne doctor`'s
    // agent_hosts check: the identity (NEVER the token) of every row that names a host, any runner, any status, so a
    // read-only doctor can tell a live host that a row backs from an orphan one.
    struct AgentSessionHostIdentity
    {
        std::string session_id;
        std::string status;
        std::int64_t host_pid = 0;
        std::optional<std::int64_t> host_start_time; // the Platform start token, stored as its int64 bit pattern
    };
    [[nodiscard]] std::expected<std::vector<AgentSessionHostIdentity>, Error> list_agent_session_host_identities(Database& db);

    // The adopt pass persists the ROTATEd token, only while the row still names the same host (host_pipe).
    // true = a row matched.
    [[nodiscard]] std::expected<bool, Error> set_agent_session_host_token(
        Database& db, std::string_view session_id, std::string_view host_pipe, std::string_view host_token);

    // The replay cursor ("exactly-once"): host_acked_offset = `offset`, forward only, only while the
    // row still names the host the bytes came from (host_pipe -- a restart under a new host writes fresh columns, so
    // a late job for the previous host never moves the new host's cursor). Called in the SAME write job (and
    // transaction) that appends the bytes below `offset` to the transcript. true = moved.
    [[nodiscard]] std::expected<bool, Error> advance_agent_session_host_offset(
        Database& db, std::string_view session_id, std::string_view host_pipe, std::int64_t offset);

    // The ONLY write path for agent_session.reported_at/
    // report_outcome (v60). Called from handle_orchestrator_report_action
    // (ToolsOrchestrator.cpp) right alongside the pre-existing
    // Storage::create_session_report insert — that call remains the
    // durable, full-fidelity record (every report, append-only); this one
    // is the cheap, single-row mirror orchestrator(action="wait") polls
    // instead of joining session_report on every tick. Unconditionally
    // sets reported_at=now/report_outcome=outcome (a later report simply
    // overwrites the mirror with its own newer outcome — "the latest
    // report" is exactly what a lead polling wait wants to see). A no-op
    // (still success) for an unknown session_id, same best-effort tier as
    // set_os_pid above — the report itself already durably landed in
    // session_report either way, so a failed mirror write here must never
    // fail the report call.
    //
    // Also bumps report_seq by
    // 1 on EVERY call, including a second/Nth report from the same
    // session (verified not rejected as a duplicate anywhere in this
    // path) — the monotonic counter orchestrator(action="wait")'s default
    // `until="report"` now compares against instead of reported_at's own
    // second-resolution timestamp (see report_seq's own Schema.cpp
    // comment for why the timestamp alone isn't safe for this).
    [[nodiscard]] std::expected<void, Error> set_session_reported(Database& db, std::string_view session_id, std::string_view outcome);

    // The PID-only last-resort stop exists for exactly this
    // gap: a row whose owning
    // AgentSessionRegistry is unreachable (a gone daemon, a scoping gap,
    // or any future reason) has nothing left to act on but session_id
    // UNLESS os_pid was recorded — this turns that into a real, narrowly
    // guarded recovery path instead of "only Task Manager can fix this."
    //
    // Deliberately on the STORE side rather than
    // AgentSessionRegistry::stop_by_pid, which is what this task's own
    // brief first proposed: AgentSessionRegistry
    // (Orchestrator/AgentSessionRegistry.hpp) has NO Storage dependency by
    // design — see that header's own file comment, and CMakeLists.txt's
    // kaarne_core target comment on why AgentSessionRegistry is linked
    // unconditionally, unlike kaarne_storage (gated on
    // KAARNE_ENABLE_STORAGE). Moving this guard into that module would mean
    // giving it a hard Storage dependency it deliberately doesn't have —
    // an architecture change out of this task's own scope — so the row
    // this function reads/writes is only reachable from here.
    //
    // `expected_image_path` is the pid-reuse guard's other half: the
    // CALLER states which harness executable path this session's process
    // is supposed to be running (the harness command line actually used
    // to launch it, or the instance's configured harness executable —
    // this store has no opinion on how that's resolved, only that it must
    // be supplied and checked). Compared case-insensitively (Windows path
    // semantics) against QueryFullProcessImageNameW's own live answer for
    // the pid, obtained AFTER OpenProcess succeeds — never assumed from
    // the row, never from the process name alone. A mismatch REFUSES
    // (returns an error naming both paths) rather than killing — this is
    // the one guard standing between "the original process already
    // exited and something else now happens to own that pid" and
    // TerminateProcess-ing a completely unrelated process, exactly the
    // failure mode the standing PID-only-kill safety rule exists to
    // prevent.
    //
    // Refuses (touches neither the process nor the row) when: the session
    // doesn't exist, os_pid is NULL (nothing recorded to act on),
    // OpenProcess fails (the pid is gone or inaccessible — this function
    // doesn't know which, and treats both as "can't safely proceed"
    // rather than guessing), QueryFullProcessImageNameW fails, or the
    // image path mismatches. On a genuine match: TerminateProcess, a
    // bounded WaitForSingleObject, then update_agent_session flips the
    // row to 'killed' (stamping closed_at) regardless of whether the wait
    // actually observed the exit within the bound — TerminateProcess was
    // already issued, so the row records intent-plus-action, not a
    // confirmed-dead certificate; a caller needing the latter polls the
    // pid/row itself afterward. Logs exactly one distinct line to
    // .kaarne/server.log either way (this store's own write_stop_by_pid_log
    // helper, same fopen/fprintf/fclose convention Database.cpp/
    // PeriodicBackup.cpp/WriteQueue.cpp already established — Storage::
    // must not depend on Mcp::write_lifecycle_log) so this path is
    // observable, never silent.
    [[nodiscard]] std::expected<void, Error> stop_by_pid(
        Database& db, std::string_view session_id, std::string_view expected_image_path);

    // Test seam — runs inside stop_by_pid immediately before
    // its terminate call, AFTER the pid-reuse guard has opened and
    // image-verified the process and after the descendant pre-pass, with the
    // recorded pid. Lets a test make "the target died right as the cascade
    // reached for it" deterministic (kill it inside the hook and wait for it
    // to be signaled) instead of racing the OS's asynchronous teardown
    // against the image query. Unset (the default, and always in
    // production) it does nothing. Process-wide; a test sets it with an RAII
    // guard and clears it (an empty function) before returning.
    using StopByPidBeforeTerminateHook = std::function<void(std::int64_t pid)>;
    void set_stop_by_pid_before_terminate_hook_for_testing(StopByPidBeforeTerminateHook hook);

    // Cumulative model usage for one session (v82
    // agent_session.usage_* columns, written only by Storage/UsageIngest).
    // `turns` = distinct model API calls; `context_tokens` = the newest
    // main-thread call's input + cache tokens (current context size).
    struct AgentSessionUsage
    {
        std::int64_t turns = 0;
        std::int64_t input_tokens = 0;
        std::int64_t cache_creation_tokens = 0;
        std::int64_t cache_read_tokens = 0;
        std::int64_t output_tokens = 0;
        std::int64_t context_tokens = 0;
    };

    struct AgentSessionRow
    {
        std::string session_id;
        std::int64_t workspace_id = 0;
        std::optional<std::int64_t> repo_id;
        std::string external_session_id; // empty = none
        std::string harness;             // empty = none
        std::string runner;              // empty = none (local, v0's own convention)
        std::string status;              // running | exited | killed
        std::string title;               // empty = none
        std::optional<std::int64_t> author_id;
        std::string created_at;
        std::string updated_at;
        std::string closed_at; // empty = still open
        std::optional<int> exit_code;
        std::string model;           // empty = launched without --model
        std::string permission_mode; // empty = launched without --permission-mode
        std::string effort;          // empty = launched without --effort
        std::string working_dir;     // empty = unrecorded (pre-v31 row)
        std::string endpoint_id;     // empty = no lifetime binding (pre-v37 row, or ambient-default launch)
        std::string credential_id;   // empty = no explicit credential chosen (pre-v41 row, or ambient/legacy path)
        bool is_quick = false;       // v46: spawned from the right-rail quick-chat tenant
        std::string role;            // v49: the agent_profile role NAME that launched this session, empty = ad-hoc
        // v56 — REAL
        // incremental counters, bumped by the SSE relay's own drain path
        // (see bump_agent_session_counters below) rather than recomputed
        // by a rescan. 0 for a session with no transcript yet, or a
        // pre-v56 row the backfill migration didn't find any transcript
        // for.
        std::int64_t turn_count = 0;
        std::int64_t tool_call_count = 0;
        std::int64_t files_touched = 0;
        // Internal bookkeeping, not a user-facing counter — the
        // agent_transcript_event cursor through which turn_count/
        // tool_call_count/files_touched are already accounted for. See
        // bump_agent_session_counters' own comment.
        std::int64_t counters_synced_event_id = 0;
        // v59 — the OS pid this session's child
        // process was spawned under, written by set_os_pid right after
        // AgentProcess::spawn succeeds. nullopt for a pre-v59 row, or one
        // whose caller never wired the write-back through (best-effort,
        // see set_os_pid's own header comment) — NOT a guarantee every
        // running session has one. Left populated after the process exits
        // too (history, per set_os_pid's own comment) — `status` says
        // whether the row is live, not this column.
        std::optional<std::int64_t> os_pid;
        // v60 ("orchestrator wait is unreliable as a
        // blocking primitive") — a denormalized mirror of the LATEST
        // session_report row, written by set_session_reported below. See
        // that column's own comment in Schema.cpp for why this duplicates
        // (rather than replaces) SessionReportStore's own durable,
        // append-only table. nullopt = orchestrator(action="report") has
        // never been called for this session.
        std::optional<std::string> reported_at;
        std::optional<std::string> report_outcome; // "done" | "blocked" | "failed" | ... (free string, mirrors SessionReportRow::outcome)
        // Bumped by
        // set_session_reported on every orchestrator(action="report")
        // call for this session. 0 for a session that has never reported
        // (or a pre-v66 row). See that column's own Schema.cpp comment
        // for why this exists alongside reported_at rather than replacing
        // it: reported_at's `datetime('now')` write is second-resolution,
        // too coarse to reliably tell "a wait call and a report landed in
        // the same wall-clock second" apart from "the report predates the
        // wait." Surfaced as `reportSeq` on `orchestrator get`/`sessions`/
        // `wait` rows.
        std::int64_t report_seq = 0;
        // See AgentSessionSpawnSettings'
        // own comment on this same-named field for the full reasoning.
        // false for every pre-v63 row (that row was launched before this
        // opt-in existed). Surfaced on the board/`orchestrator get` JSON
        // as `permissionPrompts` (AgentSessionJson.cpp) -- the row is the
        // truth a human reads (a human can override
        // from the board).
        bool enable_permission_prompts = false;
        // See AgentSessionUsage above.
        AgentSessionUsage usage;
        // context-rotation lineage.
        // All nullopt for a session that never rotated. lineage_id is the
        // ROOT session's id shared by the whole chain; rotation_iteration is
        // 1 for the root and +1 per successor; rotated_from_session_id is the
        // direct predecessor (at most one successor per predecessor, a UNIQUE
        // partial index); rotated_at_tokens is the predecessor's context
        // size when the rotation fired (nullopt for a backfilled link).
        std::optional<std::string> lineage_id;
        std::optional<std::int64_t> rotation_iteration;
        std::optional<std::string> rotated_from_session_id;
        std::optional<std::int64_t> rotated_at_tokens;
        // See AgentSessionSpawnSettings. "replace" and
        // empty for every pre-v90 row.
        std::string instruction_mode = "replace";
        std::string launch_context;
        // See AgentSessionSpawnSettings;
        // codex_cli_version is written by set_agent_session_codex_cli_version.
        // nullopt for every Claude row and every pre-v93 row.
        std::optional<std::string> codex_approval_policy;
        std::optional<std::string> codex_sandbox;
        std::optional<std::string> codex_cli_version;
        // The launch binding (AgentSessionProvenance).
        // Empty policy_id = a pre-v98 row (resolved through the frozen
        // legacy_role_alias) or an ad-hoc launch.
        std::string policy_id;
        std::int64_t policy_revision = 0;
        std::string variant_id;
        std::int64_t variant_revision = 0;
        std::string selected_by;
        // See AgentSessionProvenance::metered_grant.
        // Empty for a launch that was not metered and every pre-v118 row.
        std::string metered_grant;
        // When the row went 'sleeping',
        // and an orchestrator(action="sleep") not yet acted on. Empty = NULL.
        std::string slept_at;
        std::string sleep_requested_at;
        // See AgentSessionProvenance::scope_repo_id.
        // nullopt for a workspace-only launch and every pre-v103 row.
        std::optional<std::int64_t> scope_repo_id;
        // The context-rotation
        // attempt record (set_rotation_attempt_state). nullopt state = never
        // attempted. rotation_next_attempt_at unset on a "failed" row = the
        // daemon gave up (rotationFailed on the JSON row).
        std::optional<std::string> rotation_state;
        std::int64_t rotation_attempts = 0;
        std::optional<std::string> rotation_last_error;
        std::optional<std::string> rotation_last_attempt_at;
        std::optional<std::string> rotation_next_attempt_at;
        std::int64_t rotation_report_seq = 0;
        // See AgentSessionSpawnSettings. nullopt for
        // every pre-v114 row (and any launch that recorded none).
        std::optional<std::string> prompt_resolution;
        // See AgentSessionProvenance. nullopt org_chart_id
        // for a launch no chart governed and every pre-v130 row.
        std::optional<std::int64_t> org_chart_id;
        std::int64_t org_chart_revision = 0;
        std::string org_node;
        std::string org_chart_warnings;
        // See AgentSessionProvenance. "" for every pre-v139 row.
        std::string org_bound_by;
        std::string org_bound_at;
        // The auto-resume record after a
        // model API error (set_api_resume_state). nullopt = NULL column; a
        // session never in an episode has nullopt state, 0 attempts.
        std::optional<std::string> api_resume_state;
        std::int64_t api_resume_attempts = 0;
        std::optional<std::string> api_resume_class;
        std::optional<std::string> api_resume_first_error_at;
        std::optional<std::string> api_resume_next_at;
        std::optional<std::string> api_resume_last_error;
        std::int64_t api_resume_day_count = 0;
        std::optional<std::string> api_resume_day;
    };

    // The
    // api_resume_state vocabulary (Schema.cpp kAgentSessionApiResumeColumns;
    // plain TEXT, no CHECK, like rotation_state). NULL = no episode.
    inline constexpr std::string_view kApiResumeStateScheduled = "scheduled";
    inline constexpr std::string_view kApiResumeStateResuming = "resuming";
    inline constexpr std::string_view kApiResumeStateGaveUp = "gave_up";
    inline constexpr std::string_view kApiResumeStateNeedsOwner = "needs_owner";
    inline constexpr std::string_view kApiResumeStateCancelled = "cancelled";

    // One write of the api-resume record, RotationAttemptUpdate's semantics:
    // every field is optional, unset = the column is left alone; a text field
    // set to "" writes NULL. `attempts` (absolute) wins over `attempts_delta`
    // (added to the stored count); `day_count` likewise over
    // `day_count_delta`. `first_error_at` / `day` are written as given (UTC
    // "YYYY-MM-DD HH:MM:SS" / "YYYY-MM-DD"); `stamp_first_error` writes
    // api_resume_first_error_at = now instead (it wins over `first_error_at`).
    // `next_in_seconds` writes api_resume_next_at = datetime('now', +N
    // seconds); a negative N writes NULL. Touches no other column (updated_at
    // included -- a resume record is not board activity). true = a row matched.
    struct ApiResumeUpdate
    {
        std::optional<std::string> state;
        std::optional<std::int64_t> attempts;
        std::int64_t attempts_delta = 0;
        std::optional<std::string> error_class;
        std::optional<std::string> first_error_at;
        bool stamp_first_error = false;
        std::optional<std::int64_t> next_in_seconds;
        std::optional<std::string> last_error;
        std::optional<std::int64_t> day_count;
        std::int64_t day_count_delta = 0;
        std::optional<std::string> day;
        // An absolute api_resume_next_at ("YYYY-MM-DD HH:MM:SS" UTC, "" = NULL) computed on the
        // pass's own clock (so a test can inject it); wins over next_in_seconds.
        std::optional<std::string> next_at;
    };
    [[nodiscard]] std::expected<bool, Error> set_api_resume_state(Database& db, std::string_view session_id, const ApiResumeUpdate& update);

    // Every session whose api_resume_state is 'scheduled' or 'resuming' (the rows the auto-resume
    // pass must look at whatever their process does), oldest next_at first. One indexed-free scan of agent_session;
    // the set is tiny (an episode lasts minutes).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_active_api_resume_session_ids(Database& db);

    // The auto-resume record of each of `session_ids` that is DOWN (api_resume_state scheduled |
    // resuming | gave_up | needs_owner) -- ONE `session_id IN (...)` statement on the primary key; an id with no such
    // record is absent. No ids, no statement. The caller chunks the ids (the board's leadDown of unlisted parents).
    struct ApiResumeDownRecord
    {
        std::string session_id;
        std::string state;
        std::optional<std::string> error_class;
        std::optional<std::string> first_error_at;
        std::optional<std::string> next_at;
    };
    [[nodiscard]] std::expected<std::vector<ApiResumeDownRecord>, Error> list_api_resume_down_records(
        Database& db, std::span<const std::string> session_ids);

    // The rotation_state
    // vocabulary (Schema.cpp kAgentSessionRotationAttemptColumns).
    inline constexpr std::string_view kRotationStateRequested = "requested";
    inline constexpr std::string_view kRotationStateAwaitingReport = "awaiting_report";
    inline constexpr std::string_view kRotationStateLaunching = "launching";
    inline constexpr std::string_view kRotationStateFailed = "failed";
    inline constexpr std::string_view kRotationStateDone = "done";
    // No migration: rotation_state
    // is plain TEXT. `deferred`: over its threshold, no attempt begun, the
    // reason in rotation_last_error and rotation_last_attempt_at = when that
    // reason was recorded. `manual_requested` / `manual_deferred`: a user's
    // force-rotate (request_manual_rotation below) waiting for the daemon's
    // next pass or its next rest / waiting on a blocker named in
    // rotation_last_error. The manual states are the durable request, for the
    // whole attempt until its launch (a daemon restart picks it up again): the
    // HTTP thread never touches the drain thread's ContextRotationState.
    // `done_synthetic`: rotated, and
    // the successor's handoff was written by the daemon
    // (a forced rotation needs no note from the session), so it is marked here.
    inline constexpr std::string_view kRotationStateDoneSynthetic = "done_synthetic";
    inline constexpr std::string_view kRotationStateDeferred = "deferred";
    inline constexpr std::string_view kRotationStateManualRequested = "manual_requested";
    inline constexpr std::string_view kRotationStateManualDeferred = "manual_deferred";

    // One write of the attempt record. Every field is optional: unset =
    // the column is left alone. `state` or `last_error` set to "" writes NULL.
    // `attempts` (an absolute value, e.g. 1 for a new round) wins over
    // `attempts_delta` (added to the stored count). `stamp_attempt` writes
    // rotation_last_attempt_at = datetime('now'). `next_attempt_in_seconds`
    // writes rotation_next_attempt_at = datetime('now', +N seconds); a
    // negative N writes NULL. Touches no other column (updated_at included
    // -- an attempt is not board activity). true = a row matched.
    struct RotationAttemptUpdate
    {
        std::optional<std::string> state;
        std::optional<std::int64_t> attempts;
        std::int64_t attempts_delta = 0;
        std::optional<std::string> last_error;
        bool stamp_attempt = false;
        std::optional<std::int64_t> next_attempt_in_seconds;
        std::optional<std::int64_t> report_seq;
    };
    [[nodiscard]] std::expected<bool, Error> set_rotation_attempt_state(
        Database& db, std::string_view session_id, const RotationAttemptUpdate& update);

    // Records a user's force-rotate on the row, atomically:
    // only a RUNNING session whose rotation is not `launching` matches (a
    // launch already under way is that rotation; a stopped session has nothing
    // to rotate). `state` is kRotationStateManualRequested or
    // kRotationStateManualDeferred, `reason` the blocker ("" = NULL). A new
    // round restarts the attempt count, unless an attempt is in flight (the pass
    // adopts a threshold one; a forced one simply carries on). Clears any pending
    // retry. true = a row matched.
    [[nodiscard]] std::expected<bool, Error> request_manual_rotation(
        Database& db, std::string_view session_id, std::string_view state, std::string_view reason);

    // Records the codex-cli version a
    // Codex session's app-server reported in its initialize reply. An UPDATE by
    // id, never an insert: true = a row matched, false = no such row (yet) --
    // the launch routes create the row after registry start(), so the reply can
    // arrive first; the caller (the session's SessionDelivery worker, through a
    // WriteQueue post) retries on false. Touches no other column (updated_at
    // included -- a handshake fact is not board activity).
    [[nodiscard]] std::expected<bool, Error> set_agent_session_codex_cli_version(
        Database& db, std::string_view session_id, std::string_view cli_version);

    // A LIVE effort change. Plain UPDATE of effort (empty =
    // NULL) and updated_at -- unlike resume_agent_session it does NOT touch
    // status / closed_at / exit_code / model / permission_mode. true = a row
    // matched.
    [[nodiscard]] std::expected<bool, Error> update_agent_session_effort(
        Database& db, std::string_view session_id, std::string_view effort);

    [[nodiscard]] std::expected<std::optional<AgentSessionRow>, Error> get_agent_session(
        Database& db, std::string_view session_id);

    // Replaces agent_session.prompt_resolution verbatim (the caller built the JSON; this
    // writes the one column and touches neither status nor updated_at). true = a row matched.
    [[nodiscard]] std::expected<bool, Error> set_agent_session_prompt_resolution(
        Database& db, std::string_view session_id, std::string_view prompt_resolution_json);

    // Schema v95 column agent_session.
    // launched_device_id: which phone started an Ask AI chat. Written once,
    // right after create_agent_session, by the launch route for a device
    // token only. true = a row matched. Kept out of AgentSessionRow on
    // purpose: only the device allowlist reads it.
    [[nodiscard]] std::expected<bool, Error> set_agent_session_launched_device(
        Database& db, std::string_view session_id, std::string_view device_id);

    // The session's launched_device_id: nullopt when there is no such session,
    // an empty string when the session was not launched from a device.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> get_agent_session_launched_device(
        Database& db, std::string_view session_id);

    // v103: the scope a session was
    // launched with, resolved to names in one read -- the session's
    // workspace slug, plus the scope repo's canonical root_path
    // ("<workspace>/<key>", the same repo key resolve_path_owner reports)
    // when scope_repo_id names a repo that still exists in that workspace
    // (a NULL or dangling scope_repo_id reads as workspace-only, empty).
    // nullopt when there is no such session. Read by the nested per-session
    // MCP process's default-scope resolver (ToolsMemory scope_for_cwd).
    struct AgentSessionScope
    {
        std::string workspace_slug;
        std::string repo_key; // empty = workspace-only scope
    };
    [[nodiscard]] std::expected<std::optional<AgentSessionScope>, Error> get_agent_session_scope(
        Database& db, std::string_view session_id);

    // `work get fields=["usage"]` on a task: the
    // SUM of every usage counter over the sessions born from that work item
    // (work_link owner=<kind,id> --spawned--> session), plus how many
    // sessions that is. context_tokens is left 0 (a sum of context sizes
    // means nothing). One aggregate query, bounded by the spawned links.
    struct AgentSessionUsageRollup
    {
        std::int64_t sessions = 0;
        AgentSessionUsage usage;
    };
    [[nodiscard]] std::expected<AgentSessionUsageRollup, Error> sum_agent_session_usage_for_origin(
        Database& db, std::string_view owner_kind, std::string_view owner_id);

    // Resolves a harness's own session id back to Kaarne's — the
    // cross-reference identity's whole point ("relates to, but doesn't
    // require"). `workspace_id` scopes the lookup the same way every other
    // store in this codebase scopes id resolution. nullopt = no
    // agent_session row has attached this external id (yet, or ever —
    // plenty of harnesses and every hook-captured memory.kind='session'
    // record never go through this table at all).
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_agent_session_by_external_id(
        Database& db, std::string_view external_session_id, std::int64_t workspace_id);

    struct AgentSessionFilter
    {
        std::optional<std::string> status;
        // Mirrors TaskFilter::parentless — sessions with NO work_link row
        // pointing at them (target_kind='session') at all: the
        // ad-hoc/"Ad-hoc" board group.
        bool ad_hoc_only = false;
        // v46: quick-chat sessions are
        // filtered from the default board view, with a toggle to reveal
        // them — false is the honest board default, not an oversight.
        bool include_quick = false;

        // Bounds an otherwise-unbounded `?workspace=all` board poll
        // to the newest N rows (updated_at DESC, this query's own existing
        // order) instead of scanning/returning every session ever
        // recorded. nullopt (every pre-existing caller) preserves today's
        // unbounded behavior exactly — only a caller that explicitly opts
        // in (ApiRoutes.cpp's `?limit=`/`?offset=`, wired from the
        // dashboard's own sessionStore.js poll) pays anything different.
        // `offset` is ignored unless `limit` is also set — pagination
        // without a bound is meaningless.
        std::optional<std::int64_t> limit;
        std::optional<std::int64_t> offset;

        // Only lineage HEADS --
        // sessions no other session names as rotated_from_session_id (a
        // never-rotated session is its own head). One card per lineage on the
        // board. NOT EXISTS via the unique rotated_from index.
        bool heads_only = false;
    };

    // HOTFIX-
    // board's own real fix (b) left `limit` an opt-in (nullopt = unbounded,
    // unchanged from before that task): the dashboard's poll opts in
    // (`?limit=200`), but any OTHER caller — a fresh MCP session, a stray
    // curl, orchestrator(action="sessions") with no `status` — still gets
    // the fully unbounded shape, which is exactly the query this task's own
    // profiling measured at ~510-580ms at 2,003 rows even after HOTFIX-
    // board bounded the per-row enrichment reads (the base SELECT + ancestry
    // + per-row repo/workspace/backlinks lookups + JSON serialisation still
    // ran for every row). The new rule, applied by ApiRoutes.cpp's list
    // route and ToolsOrchestrator.cpp's `sessions` action alike: a caller
    // that passes neither `status` nor an explicit `limit` gets THIS many
    // rows (newest `updated_at` first — list_agent_sessions[_for_workspaces]'s
    // own existing ORDER BY), not everything. An explicit `?limit=0` /
    // `?limit=all` (HTTP) or `limit: 0` (MCP) still reaches the genuinely
    // unbounded path for a caller that really needs it — see those two call
    // sites' own comments for why that path runs its list+serialise pass
    // outside dispatch_mutex_ instead of paying this default's absence
    // under the lock.
    inline constexpr std::int64_t kDefaultAgentSessionListLimit = 500;

    // Newest-updated-first — list_plans' own ordering convention; a live
    // board reads "what's active/most recent" first.
    [[nodiscard]] std::expected<std::vector<AgentSessionRow>, Error> list_agent_sessions(
        Database& db, std::int64_t workspace_id, const AgentSessionFilter& filter);

    // The genuine all/set-filtered query the single-workspace overload above
    // deliberately can't answer: a REAL SQL query, not the existing
    // overload N+1-looped over a workspace list at the call site (an
    // anti-pattern; `orchestrator(action="sessions")` calls this
    // instead).
    //   - `workspace_ids` nullopt  -> every workspace, no filter at all
    //     (the admin case: "all" resolves to literally everything).
    //   - `workspace_ids` a vector -> exactly those ids, via a real SQL
    //     IN(...) (the non-admin case: "all" resolves to their own
    //     membership set, Storage::workspaces_for_principal). An EMPTY
    //     vector is a real, valid input (a principal with zero
    //     memberships) and short-circuits to an empty result without
    //     touching the database at all — "IN ()" is invalid SQL, not an
    //     edge case worth a round trip.
    // Same newest-updated-first ordering as list_agent_sessions, merged
    // across every included workspace (not grouped by workspace first).
    [[nodiscard]] std::expected<std::vector<AgentSessionRow>, Error> list_agent_sessions_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, const AgentSessionFilter& filter);

    // Without this, nothing could ever
    // remove a session row, so every launch attempt — including
    // ones that died instantly — would stay on the board forever.
    // This is a full purge, not a
    // soft-delete: the row itself, every agent_transcript_event for it
    // (transcript's own header comment's "no delete" is about individual
    // events during a session's life, not the session's own removal), and
    // any work_link row naming it (either direction — the schema comment
    // on agent_session says target_kind='session' is the only direction
    // ever written today, but this clears owner_kind='session' too rather
    // than assume that never changes). Caller decides whether a RUNNING
    // session may be deleted (the route kills it first); this store layer
    // has no opinion on status. Returns false (not an error) if the id
    // doesn't exist — "already gone" is a success, same as delete_endpoint.
    //
    // Deleting a MIDDLE (or root) link of
    // a rotation chain splices it in the same transaction -- the deleted
    // session's successor takes over the deleted session's
    // rotated_from_session_id (so the chain stays connected, and a deleted
    // root's successor becomes the new root with NULL). Iterations are NOT
    // renumbered and lineage_id is kept (opaque). The rotated_to work_link of
    // the deleted session is removed with the rest of its links, as before.
    //
    // The deleted session's
    // spawned_by CHILDREN are not orphaned -- they are handed to the deleted
    // row's rotation successor if it has one, else to the deleted row's own
    // parent (else, when it was a root, they become roots).
    [[nodiscard]] std::expected<bool, Error> delete_agent_session(Database& db, std::string_view session_id);

    // Records predecessor ->
    // successor in ONE transaction: pred.lineage_id = COALESCE(lineage_id,
    // pred id), pred.rotation_iteration = COALESCE(iteration, 1), then
    // successor gets lineage_id = pred's, rotation_iteration = pred's + 1,
    // rotated_from_session_id = pred, rotated_at_tokens = `at_tokens`. A
    // 3-chain A->B->C therefore ends iterations 1, 2, 3 under lineage A.
    // Refused (Error, nothing written): an unknown session, pred == succ, a
    // successor that already belongs to a lineage via a DIFFERENT predecessor
    // or is itself a lineage member (it must be a fresh row), and a
    // predecessor that already has a different successor (the UNIQUE partial
    // index on rotated_from_session_id backs this up at the database).
    // Re-linking the exact same pair is an idempotent no-op success. Does not
    // touch the rotated_to work_link or the title suffix (callers keep both).
    [[nodiscard]] std::expected<void, Error> link_rotation(
        Database& db, std::string_view predecessor_id, std::string_view successor_id, std::int64_t at_tokens);

    // Upper bound on rows list_lineage returns.
    inline constexpr std::int64_t kMaxLineageRows = 50;

    // Every session of one lineage, oldest iteration first (rotation_iteration
    // ASC, session_id), bounded to kMaxLineageRows -- when a lineage is
    // longer the NEWEST kMaxLineageRows are kept (the head is always
    // present). Empty for an unknown lineage_id. `limit` overrides the bound
    // for a caller that must see EVERY member (the lineage delete).
    [[nodiscard]] std::expected<std::vector<AgentSessionRow>, Error> list_lineage(
        Database& db, std::string_view lineage_id, std::int64_t limit = kMaxLineageRows);

    // Session resume plan — a session that was 'exited' or
    // 'killed' becoming 'running' again is a transition update_agent_session
    // deliberately refuses (its own header comment: "once a session is
    // closed, status may not change again" — true for the ordinary
    // lifecycle, where AgentProcess itself has no such transition). Resume
    // breaks that invariant on purpose: a NEW AgentProcess (via
    // `--resume <external id>`) is spawned under the SAME Kaarne session_id,
    // so the row must genuinely reopen, not just record a second closing.
    // Deliberately a SEPARATE function rather than a loosened
    // update_agent_session — the two write paths mean different things
    // (a live process reporting its own end, vs. a human deliberately
    // reviving a closed conversation) and shouldn't share one code path's
    // transition rules. Unconditionally sets status='running',
    // closed_at=NULL, exit_code=NULL, slept_at=NULL, sleep_requested_at=NULL
    // (a revived session starts over); `settings` fields follow
    // create_agent_session's own empty=NULL convention (the ROUTE's job to
    // resolve "no override given" into "keep the previous value" before
    // calling this — this function has no notion of "unchanged", only
    // "set to this" or "clear"). Errors for an unknown session_id.
    [[nodiscard]] std::expected<void, Error> resume_agent_session(
        Database& db, std::string_view session_id, const AgentSessionSpawnSettings& settings);

    // Transcript relay: a v1 ownership model for
    // `runner` that needs no prior launch-through-the-command-channel
    // wiring (that full integration -- POST /api/agent-sessions actually
    // routing a launch to a runner instead of spawning locally -- is
    // still future work; see ApiRoutes.cpp's
    // own comment on the relay route). NOTE the real, current behavior
    // this claim logic must respect: the ordinary local launch route
    // hardcodes `runner = "local"` on every session it creates (a real,
    // non-empty write) -- an EMPTY `runner` column is therefore never
    // produced by that path today, only by a caller that deliberately
    // creates a session with no runner assigned yet (the future
    // launch-integration's own job, or a test constructing one directly).
    // The FIRST runner to relay for such a session claims it; every later
    // relay call from that SAME runner is a no-op confirmation. A
    // DIFFERENT runner calling this for an already-claimed session --
    // including one whose runner is literally "local" -- is refused,
    // exactly the "only the runner that owns a session may relay its
    // transcript" rule the route needs, and exactly why "local" must
    // never be treated as claimable: a locally-spawned process is fed by
    // its own in-process drain loop already, and letting some OTHER
    // runner "claim" it would race that loop for the same transcript.
    enum class RunnerClaimResult
    {
        Claimed,          // this call performed the claim (runner column was empty)
        AlreadyOwned,     // already claimed by this SAME runner_id
        OwnedByAnotherRunner,
    };

    // nullopt = no such session. Concurrency note: safe under this
    // codebase's own single dispatch_mutex_-serialized /api request
    // model (Server::register_api_routes' own comment) -- a plain
    // SELECT-then-UPDATE, not a compare-and-swap, because no two /api
    // handlers ever run concurrently against the same connection.
    [[nodiscard]] std::expected<std::optional<RunnerClaimResult>, Error> claim_agent_session_runner(
        Database& db, std::string_view session_id, std::string_view runner_id);

    // Offline reconciliation: "runner reconnect
    // reconciles actual harness state vs server expectation." Called
    // when a runner polls again with its own honest list of session ids
    // it still considers running (`still_running_session_ids`) -- every
    // row THIS runner owns that this DB still marks "running" but that
    // ISN'T in that list gets flipped to "exited" via the ordinary
    // update_agent_session path (no exit_code -- genuinely unknown, the
    // runner is the only truthful source for "did this actually end,"
    // and it's not claiming to know either, only that it's no longer
    // running). Returns the ids that were flipped, oldest-updated first
    // (empty means nothing needed reconciling -- the common, healthy
    // case). Never touches a session this runner does NOT own, even if
    // its own reported list somehow named one (a runner has no say over
    // a session it never claimed).
    //
    // `check_local_pid_liveness` (default false -- every
    // existing caller before this task keeps its exact old behavior): when
    // true, a candidate row (owned by `runner_id`, status='running', not in
    // `still_running_session_ids`) whose `os_pid` is recorded AND still
    // names a live process on THIS machine (win32_process_is_alive) is left
    // 'running' instead of being flipped -- a belt-and-suspenders guard for
    // the local-runner startup-reconciliation call site (Server.cpp), which
    // now also gates the call itself to the dashboard/HTTP process alone.
    // Only meaningful for the "local" runner -- a remote runner's os_pid
    // names a process on a DIFFERENT host, so the remote-runner reconcile
    // route (ApiRoutes.cpp POST /api/runners/me/reconcile) never passes
    // true here.
    //
    // Unreachable startup orphans: with
    // check_local_pid_liveness=true -- the startup reconcile in Server::create,
    // its ONLY caller passing true, so this is startup-only -- a live os_pid
    // that is an unreachable orphan of a previous daemon is ENDED first, then
    // flipped (and so resumed by the startup resume): only when session_process
    // recorded that exact pid with the live start token, no live recorded parent
    // (a still-running earlier daemon or host) owns it, the identity-checked
    // Orchestrator::terminate_recorded_processes delivered the kill and the
    // process is proven gone within 5 s. Each ended row gets a transcript note
    // (phase startup_orphan_ended) and a server.log line
    // `... result=orphan-ended reason=startup-orphan`. A token mismatch is never
    // signalled (flipped as `pid-reused`, as before); a row whose process could
    // not be proven gone stays 'running'. Kill and wait happen before the
    // reconcile's transaction, never under it.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> reconcile_runner_sessions(
        Database& db, std::string_view runner_id, const std::vector<std::string>& still_running_session_ids,
        bool check_local_pid_liveness = false);

    // One row per RUNNING session whose own roster profile (agent_session.
    // role resolved by name in the session's workspace, the same lookup every
    // other profile gate uses) has context_mode <> 'off' AND whose recorded
    // context (usage_context_tokens, v82) is above that profile's
    // context_threshold_tokens. One indexed join per call, so the daemon's
    // rotation pass costs one read per stride when nothing is over.
    struct ContextRotationCandidate
    {
        std::string session_id;
        std::int64_t workspace_id = 0;
        std::string role;
        std::int64_t context_tokens = 0;
        std::int64_t report_seq = 0;
        std::string context_mode;
        std::int64_t context_threshold_tokens = 0;
        std::int64_t capability_flags = 0;
    };
    [[nodiscard]] std::expected<std::vector<ContextRotationCandidate>, Error> list_context_rotation_candidates(Database& db);
    // running sessions with a pending force-rotate (rotation_state
    // manual_requested | manual_deferred), whatever their context size or
    // context mode. Same binding joins and row shape as above. Both lists leave
    // out a session with a sleep outstanding: the sleep pass owns it.
    [[nodiscard]] std::expected<std::vector<ContextRotationCandidate>, Error> list_manual_rotation_candidates(Database& db);

    // Moves every `session --spawned_by--> <child>` link
    // owned by `from_session_id` whose child is still RUNNING over to
    // `to_session_id` (the rotation successor), so the successor can wait
    // on / send to / stop the workers its predecessor launched
    // (require_target_in_own_subtree walks spawned_by). Finished children
    // stay with the predecessor -- they are its history. Returns the moved
    // child ids. A writer-thread job (UPDATE); touches Storage only.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> reparent_running_children(
        Database& db, std::string_view from_session_id, std::string_view to_session_id);

    // The two counts
    // orchestrator launch/fanout hold against the instance caps
    // (InstanceHarnessSettings.hpp's InstanceSessionCaps). Only status
    // 'running' counts -- an exited or killed row never holds a slot.
    //  - count_running_agent_sessions: every running row, all workspaces.
    //  - count_running_children: running sessions linked
    //    `parent --spawned_by--> child` (the link launch writes), the same
    //    join reparent_running_children uses.
    // Read-only.
    //
    // `excluded_session_ids` are running rows the
    // caller has PROVEN dead by process identity (pid + start token, see
    // list_running_local_session_identities) -- they do not count. Empty =
    // every running row counts (the pre-2694ab1c behaviour).
    [[nodiscard]] std::expected<int, Error> count_running_agent_sessions(
        Database& db, const std::vector<std::string>& excluded_session_ids = {});
    [[nodiscard]] std::expected<int, Error> count_running_children(
        Database& db, std::string_view parent_session_id, const std::vector<std::string>& excluded_session_ids = {});

    // What a launch needs to tell a STALE running
    // row (its real process exited, nobody closed the row) from a live one.
    // Every agent_session row with status 'running' that runs on THIS machine
    // (runner NULL, '' or 'local' -- a remote runner's pids mean nothing to
    // this process table and are never listed), with every identity this
    // database knows for it:
    //   os_pid               the session's own child pid (set_os_pid), or nullopt
    //   os_pid_start_tokens  the start_time of every session_process row of
    //                        this session whose pid == os_pid (the (pid, token)
    //                        identity the drain tick recorded; empty = not
    //                        recorded yet, e.g. a launch seconds old)
    //   host_pid/host_start_time  the agent host's identity (both set or neither)
    // Never reads an image name. Read-only; ordered by session_id.
    struct RunningSessionIdentity
    {
        std::string session_id;
        std::optional<std::int64_t> os_pid;
        std::vector<std::int64_t> os_pid_start_tokens; // opaque Platform tokens, stored as their int64 bit pattern
        std::optional<std::int64_t> host_pid;
        std::optional<std::int64_t> host_start_time;
    };
    [[nodiscard]] std::expected<std::vector<RunningSessionIdentity>, Error> list_running_local_session_identities(Database& db);

    // LAUNCH SLOT RESERVATIONS. A launch writes its
    // agent_session row only after worktree creation and the spawn, with
    // dispatch_mutex_ released in between, and it runs inside the LAUNCHING
    // session's own kaarne.exe (only the process start is proxied to the
    // daemon) -- so two launches from two different processes could each
    // count 15 running rows and both spawn. A reservation closes that gap
    // across processes: one `kaarne_meta` row
    // `launch_slot:<parent session id | ->:<random>` = <unix seconds>,
    // inserted by ONE conditional INSERT ... SELECT ... WHERE that counts
    // running rows + live reservations against the caps, so SQLite's own
    // write lock makes check-and-reserve atomic between processes. The
    // launch releases it when it returns (by then its own row exists or the
    // launch failed); a reservation older than kLaunchSlotTtlSeconds (its
    // process died mid-launch) no longer counts and is swept on the next
    // reserve. No schema change (kaarne_meta is the existing key/value table).
    inline constexpr int kLaunchSlotTtlSeconds = 900;

    struct LaunchSlotOutcome
    {
        std::optional<std::string> reservation_key; // set iff a slot was reserved
        int running = 0;                             // agent_session rows with status 'running'
        int launching = 0;                           // live reservations, every parent
        int running_children = 0;                    // the parent's running spawned_by children (0 with no parent)
        int launching_children = 0;                  // the parent's own live reservations
    };

    // A writer-thread job. Reserves a slot iff
    //   running + launching < max_running_sessions, and (with a parent)
    //   running_children + launching_children < max_children_per_parent.
    // The counts are returned either way (for the refusal text; read in the
    // same job just before the INSERT).
    //
    // `excluded_session_ids` (running rows the caller
    // proved dead by pid + start token) count toward neither cap, in the counts
    // AND in the INSERT's own condition. Excluding a proven-dead row is
    // monotone -- a (pid, start token) that has exited never runs again -- so
    // the one-statement check-and-reserve stays atomic across processes (on
    // SQLite by its write lock;: on Postgres, READ COMMITTED,
    // by a transaction behind Connection::lock_in_transaction).
    [[nodiscard]] std::expected<LaunchSlotOutcome, Error> reserve_launch_slot(
        Database& db, const std::optional<std::string>& parent_session_id, int max_running_sessions, int max_children_per_parent,
        const std::vector<std::string>& excluded_session_ids = {});
    // A writer-thread job; deleting an absent key is not an error.
    [[nodiscard]] std::expected<void, Error> release_launch_slot(Database& db, std::string_view reservation_key);

    // ---- chart node counts ----------------------
    //
    // A chart node's caps count what a session holds whether or not its process
    // is up: running + sleeping (risk 9). The instance caps
    // above keep counting running rows alone, and a launch passes both.
    //
    // THE RACE. Launch writes its row after the worktree and the spawn, with
    // dispatch_mutex_ released, in the launching session's own kaarne.exe. Two
    // launches could each count 5 of 6 and both start. reserve_org_node_slot
    // closes that like reserve_launch_slot does: it counts and reserves inside
    // ONE write transaction (BEGIN IMMEDIATE, so another process's reservation
    // or row insert cannot fall between them; on Postgres, where that BEGIN
    // serialises nothing, Connection::lock_in_transaction orders the reservers
    // and count_org_node_sessions' read order covers a row landing meanwhile),
    // keeping a kaarne_meta row
    // `org_slot:<chart>:<node>:<variant id|->:<parent|->:<random>` =
    // <unix seconds> until the launch returns. Released with
    // release_launch_slot; past kLaunchSlotTtlSeconds it stops counting (the
    // launching process died) and the next reserve sweeps it. The overlap
    // between a launch's row and its reservation errs toward refusing.
    //
    // UNBOUND LIVE SESSIONS. A session that
    // was running or sleeping before the chart existed has no org_chart_id, so no
    // bound-row count sees it. When the request names a workspace and a predicate,
    // each such live row of that workspace is shown to the predicate with its
    // policy key, variant, parent and the parent's node on this chart; a yes counts
    // it on this node like a bound row (and as OrgNodeCounts::unbound).
    struct OrgUnboundSession
    {
        std::string session_id;
        std::string policy_key;       // "" = the row carries no role policy
        std::string variant_id;       // "" = none
        bool sleeping = false;
        std::string parent_session_id;  // "" = the operator launched it
        std::string parent_node;      // the parent's node when the parent is bound to THIS chart, else ""
    };

    struct OrgNodeSlotRequest
    {
        std::int64_t chart_id = 0;
        std::string node;
        std::string variant_id; // "" = this launch has no variant
        std::optional<std::string> parent_session_id; // nullopt = the operator
        // Running rows proven dead: they hold no slot here either.
        std::vector<std::string> excluded_session_ids;
        // Both set = count unbound live sessions (see above). Pure, no I/O.
        std::optional<std::int64_t> workspace_id;
        std::function<bool(const OrgUnboundSession&)> counts_unbound_here;
    };

    // Each "live" counts running + sleeping rows; each "launching" counts live
    // reservations. The two are kept apart so a refusal can name them.
    struct OrgNodeCounts
    {
        int live = 0;      // on this node of this chart, any revision, plus the unbound sessions counted onto it
        int sleeping = 0;  // of those
        int unbound = 0;   // of `live`: rows with no chart binding that the request's predicate placed here
        int launching = 0;
        int variant_live = 0; // of `live`, on the request's variant
        int variant_launching = 0;
        int under_parent_live = 0; // of `live`, spawned by the request's parent
        int under_parent_sleeping = 0;
        int under_parent_unbound = 0; // of `under_parent_live`
        int under_parent_launching = 0;
        int parent_children_live = 0; // the parent's children on ANY node, bound or not
        int parent_children_sleeping = 0;
        int parent_children_launching = 0; // the parent's reservations on any node of any chart
    };

    // Read-only.
    [[nodiscard]] std::expected<OrgNodeCounts, Error> count_org_node_sessions(Database& db, const OrgNodeSlotRequest& request);

    struct OrgNodeSlotOutcome
    {
        OrgNodeCounts counts;
        std::optional<std::string> reservation_key; // set iff `admit` said yes
    };

    // A writer-thread job. `admit` sees the counts inside the transaction and
    // decides; it must be pure (no registry, no WriteQueue). Joins a caller's
    // open transaction.
    [[nodiscard]] std::expected<OrgNodeSlotOutcome, Error> reserve_org_node_slot(
        Database& db, const OrgNodeSlotRequest& request, const std::function<bool(const OrgNodeCounts&)>& admit);

    // ---- assigning a running session to a node -------
    //
    // A Maintainer puts a live session that has no node onto a node of the chart that
    // governs it. The row's own state is re-read, the node counted and the row written
    // in ONE write transaction under the lock the slot reservers take, so a launch
    // racing for the node's last seat sees either the bound row or nothing. `slot`
    // counts the node the way a rotation does: the session's own lineage is left out
    // (it holds the seat it is taking), so `admit` asks whether anyone ELSE fills it.
    // The row is written only when it is still running or sleeping and still has no
    // node: org_chart_id NULL, or this chart with org_node "unassigned".
    struct OrgNodeBindRequest
    {
        std::string session_id;
        std::int64_t revision = 0;     // the chart revision the node was read from
        std::string bound_by;          // who assigned: "principal:<id>" or "operator"
        OrgNodeSlotRequest slot;       // chart_id + node are the target
    };

    struct OrgNodeBindOutcome
    {
        OrgNodeCounts counts;
        bool bound = false;
        // Set when the row itself refused (its state changed since the caller read it):
        // the sentence says why. Empty with bound false = `admit` said no.
        std::string refusal;
        std::string bound_at; // "YYYY-MM-DD HH:MM:SS" UTC, when bound
    };

    // A writer-thread job. `admit` must be pure (no registry, no WriteQueue). Joins a
    // caller's open transaction.
    [[nodiscard]] std::expected<OrgNodeBindOutcome, Error> bind_agent_session_org_node(
        Database& db, const OrgNodeBindRequest& request, const std::function<bool(const OrgNodeCounts&)>& admit);

    // ---- launch grants ----
    //
    // A session on a node's launchNeedsOkFrom node hands ONE launch of that node to
    // another session's lineage: a kaarne_meta row, no table
    //   `launch_ok:<chart>:<node>:<ok node>:<grantee lineage>:<origin task|->:<random>`
    //   = the unix second it expires (issued + its TTL, at most 30 minutes).
    // The grantee lineage is COALESCE(lineage_id, session_id), so a rotation keeps it;
    // `-` = any origin. The launch gate looks the grant up inside the reservation's
    // transaction and deletes it (consume_launch_grant) only once the caps admitted.
    // Expired rows are swept by reserve_org_node_slot, in the transaction that sweeps
    // the org_slot rows, and by issue_launch_grant.
    inline constexpr std::string_view kLaunchGrantPrefix = "launch_ok:";
    inline constexpr std::int64_t kLaunchGrantTtlSeconds = 1800;

    struct LaunchGrantIssue
    {
        std::int64_t chart_id = 0;
        std::string node;            // the node the grant lets the grantee launch
        std::string ok_node;         // that node's launchNeedsOkFrom when issued
        std::string grantee_lineage;
        std::string origin_id;       // "" = any origin
        std::int64_t ttl_seconds = kLaunchGrantTtlSeconds;
    };

    struct IssuedLaunchGrant
    {
        std::string key;
        std::int64_t expires_at = 0; // unix seconds
    };

    // A writer-thread job. Refuses (Error) a segment that is empty or holds a ':'.
    [[nodiscard]] std::expected<IssuedLaunchGrant, Error> issue_launch_grant(Database& db, const LaunchGrantIssue& grant);

    struct LaunchGrantQuery
    {
        std::int64_t chart_id = 0;
        std::string node;
        std::string ok_node;         // the node's launchNeedsOkFrom NOW (a chart edit voids older grants)
        std::string grantee_lineage; // the launcher's lineage
        std::string origin_id;       // the launch's origin task, "" = none
    };

    struct LiveLaunchGrant
    {
        std::string key;
        std::string origin_id; // "" = any origin
        std::int64_t expires_at = 0;
    };

    // What the launcher's grants say. `live` is what can be spent now, origin-bound
    // grants first; the rest only words a refusal.
    struct LaunchGrantLookup
    {
        std::vector<LiveLaunchGrant> live;
        std::optional<std::int64_t> expired_at; // the newest expiry of an otherwise matching, expired grant
        std::string stale_ok_node;              // a live grant from a node that is no longer the OK node
        bool other_grantee = false;             // a live grant on this node for another lineage
        bool other_origin = false;              // a live grant for this lineage, bound to another task
    };

    // Inside an open transaction it first takes the lock the slot reservers take
    // (Postgres), so the grant it sees is the one a consume in the same
    // transaction deletes.
    [[nodiscard]] std::expected<LaunchGrantLookup, Error> find_launch_grants(Database& db, const LaunchGrantQuery& query);

    // DELETE of exactly `key`; true iff it removed one row (Database::changes() == 1).
    // False = already spent or swept: a racing launch won.
    [[nodiscard]] std::expected<bool, Error> consume_launch_grant(Database& db, std::string_view key);

    // "YYYY-MM-DD HH:MM:SS UTC".
    [[nodiscard]] std::string format_launch_grant_time(std::int64_t unix_seconds);

    // The sessions holding a node right now (running + sleeping), oldest first.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_live_org_node_sessions(
        Database& db, std::int64_t chart_id, std::string_view node);
    // The rotation lineages of those sessions (a session's own id if it never
    // rotated), by id, leaving out the sessions named in `excluded_session_ids`.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_live_org_node_lineages(
        Database& db, std::int64_t chart_id, std::string_view node, const std::vector<std::string>& excluded_session_ids);
    // Which charts have a live session on a node of this id (a wake
    // row an older binary wrote names a node and no chart).
    [[nodiscard]] std::expected<std::vector<std::int64_t>, Error> list_live_org_node_charts(Database& db, std::string_view node);
    // Read-only: live (unexpired) reservations, all of them or one parent's.
    [[nodiscard]] std::expected<int, Error> count_launch_reservations(
        Database& db, const std::optional<std::string>& parent_session_id);

    // ---- Reads moved from Mcp/ ----

    // (rotated_from_session_id, session_id) for every row whose
    // rotated_from_session_id is in `predecessor_ids` (one IN (...) query;
    // the caller keeps the list under its own bound-param cap). Step order.
    // From AgentSessionJson.cpp's batch_rotation_successors.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error> list_rotation_successor_links(
        Database& db, std::span<const std::string> predecessor_ids);

    // The three facts the stale-session rule reads (StaleSessions.cpp's
    // load_stale_db_facts), in this order: the running session ids; every
    // session with a running session at or below it via spawned_by (an
    // upward recursive walk with an in-path cycle guard); every rotation
    // link predecessor -> successor (first link per predecessor kept).
    struct StaleSessionFacts
    {
        std::unordered_set<std::string> running;
        std::unordered_set<std::string> has_running_below;
        std::unordered_map<std::string, std::string> successor_of;
    };
    [[nodiscard]] std::expected<StaleSessionFacts, Error> load_stale_session_facts(Database& db);

    // The device's phone-launched sessions the database still calls
    // running (DeviceRoutes.cpp's Ask AI busy check).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> list_running_sessions_for_device(Database& db, std::string_view device_id);

    // What a `session` work link's target is, for the
    // session ids asked about and no others -- the keyed form of WorkStore's
    // list_session_link_flags, same two answers per id.
    // `agent`: an agent_session row answers to the id (its session_id, or a
    // non-empty external_session_id). `named`: the session's record (memory
    // kind 'session') carries a title that is neither the default
    // "Claude Code session <id>" form nor the bare id. An id with NO entry in
    // the result is one the store can no longer tell (a deleted agent session
    // leaves no row and no record): callers read it as agent, not named.
    //
    // One statement per kMaxSessionTargetFlagIds distinct ids (duplicates in
    // `session_ids` are asked about once), every arm of it a primary-key or
    // index search (memory.memory_id, agent_session.session_id,
    // agent_session_external_idx) -- no scan of either table. No ids, no
    // statement.
    struct SessionTargetFlags
    {
        bool agent = false;
        bool named = false;
    };
    inline constexpr std::size_t kMaxSessionTargetFlagIds = 2000;
    [[nodiscard]] std::expected<std::unordered_map<std::string, SessionTargetFlags>, Error> get_session_target_flags(
        Database& db, std::span<const std::string> session_ids);
} // namespace kaarne::Storage
