// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A tool-call audit trail: one row per tool call, an insert-then-update pair
// bracketing a PreToolUse/PostToolUse-equivalent lifecycle, mirroring
// TranscriptStore.hpp's own shape (this file's header comment follows the
// same "why", not just "what" discipline that one sets). Unlike
// agent_transcript_event (a pure append-only stream — the raw record,
// replayed in full), tool_call is a DERIVED index over the same event
// stream, purpose-built for "which tool, how long, did it fail" queries —
// it does NOT replace TranscriptStore.
//
// Two writes per call, not one: tool_call_start (PreToolUse-equivalent)
// inserts a row with completed_at/duration_ms both NULL — that NULL IS
// the "still running" signal, read directly by tool_call_in_flight
// instead of inferred from transcript silence the way
// AgentSessionToolCall.cpp's own find_last_tool_call_span has to today.
// tool_call_complete (PostToolUse-equivalent) then closes it out.
//
// id is a plain INTEGER PRIMARY KEY (SQLite's own rowid alias), same
// convention AND same reasoning as agent_transcript_event.event_id —
// minted by the INSERT itself (`RETURNING id`, which reads the
// same rowid the former follow-up SELECT last_insert_rowid() did -- the
// shape append_transcript_event still uses, TranscriptStore.cpp:10-61),
// not a random hex id the way most other
// tables here mint their own — a "tc_" + randomblob text id was an
// early option; this deviates from that deliberately so tool_call_start
// can mirror append_transcript_event's exact shape.
//
// No purge/retention code in this v1 — insert-only, forever. Whether
// that stays forever, becomes a fixed TTL purge job, or ties to session
// archival/reap is an OPEN QUESTION still unanswered —
// this store deliberately does not guess at an answer.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct ToolCallRow
    {
        std::int64_t id{};
        std::string session_id;
        std::string name;
        std::string parameters_json; // empty = none recorded at start
        std::string result_json;     // empty = not a success completion (or still running)
        std::string error;           // empty = not a failed completion (or still running)
        std::string started_at;
        std::string completed_at;             // empty while in flight
        std::optional<std::int64_t> duration_ms; // unset while in flight
        std::string tool_use_id;              // empty = untracked / pre-v70 row (schema v70)
    };

    // Called at tool-call start (PreToolUse-equivalent). Returns the new
    // row's id, to be passed to tool_call_complete when the call
    // finishes. Refuses an empty session_id or name. `parameters_json`
    // may be empty (no parameters worth recording) — stored as NULL, not
    // an empty-string fabrication. `tool_use_id`
    // is the transcript stream's own tool_use
    // block id — ToolCallIngest.cpp already extracts this as part of its
    // open/close bookkeeping (`SessionIngestState::open_tool_use_id`);
    // this is that same value passed through, not new parsing work.
    // Empty (the default) = untracked, stored as NULL — same "honest
    // absence over fabrication" convention `parameters_json` already
    // uses, letting a caller that has no tool_use_id (e.g. a future
    // non-Claude-Code ingest path) omit it without special-casing.
    [[nodiscard]] std::expected<std::int64_t, Error> tool_call_start(
        Database& db, std::string_view session_id, std::string_view name, std::string_view parameters_json,
        std::string_view tool_use_id = {});

    // Called at tool-call end (PostToolUse-equivalent). Sets
    // completed_at = datetime('now') and duration_ms computed SERVER-SIDE
    // from julianday(completed_at) - julianday(started_at) — never
    // trusted from the caller, same reasoning
    // AgentSessionToolCall.cpp:200's own julianday arithmetic already
    // relies on for inToolForSec. Exactly one of result_json/error must
    // be set (the consistency rule) — both set, or neither,
    // is refused as a caller bug, not silently coerced. Returns `false`
    // (not an Error) for an id that doesn't exist or was already
    // completed — the same "0 rows matched the conditional UPDATE, not a
    // silent no-op success" discipline
    // AgentPermissionRequestStore::decide_permission_request already
    // uses, which is what makes this safe against a double-complete
    // race.
    [[nodiscard]] std::expected<bool, Error> tool_call_complete(
        Database& db, std::int64_t id, std::optional<std::string_view> result_json, std::optional<std::string_view> error);

    // The `error` text a row closed by
    // tool_call_close_open_for_session carries (tool_call has no ended-reason
    // column and a schema bump was out of scope, so the existing `error`
    // column doubles as the marker: a call that never reported back because
    // its session ended is, honestly, a call that did not succeed).
    inline constexpr std::string_view kToolCallEndedSessionExited = "session-exited";

    // Closes every still-open row (completed_at IS NULL) of `session_id` at
    // "now" with `error = reason` and the server-side duration_ms, same
    // arithmetic as tool_call_complete. Called from the session-exit choke
    // point (Storage::update_agent_session's exited/killed transition): a
    // session that exits mid tool call (rotation stop, crash, stop, startup
    // reconcile) never gets its PostToolUse-equivalent, and the stranded row
    // would otherwise read as "running N m" forever. Returns the number of
    // rows closed (0 = nothing was open).
    [[nodiscard]] std::expected<std::int64_t, Error> tool_call_close_open_for_session(
        Database& db, std::string_view session_id, std::string_view reason);

    enum class ToolCallSessionState
    {
        no_rows,   // this session has never had a tool_call row at all
        idle,      // rows exist, but none are currently in flight
        in_flight, // `row` below is the newest in-flight call
    };

    struct ToolCallInFlightResult
    {
        ToolCallSessionState state{ToolCallSessionState::no_rows};
        std::optional<ToolCallRow> row; // set only when state == in_flight
    };

    // Task O-k's own query, restated as SQL instead of a transcript
    // parse: the newest row for a session with completed_at IS NULL is
    // "in a tool call right now" — inToolForSec = now - started_at, a
    // later task's job to compute from `row->started_at`, not this
    // function's. Answered via the (session_id, started_at desc) index.
    // Distinguishes "no rows for this session at all" (no_rows) from
    // "rows exist, none in flight" (idle) — needed by A3's own fallback
    // decision (a pre-migration session with no tool_call rows at all
    // still needs the transcript-scan fallback; a post-migration session
    // that's simply between calls does not).
    [[nodiscard]] std::expected<ToolCallInFlightResult, Error> tool_call_in_flight(Database& db, std::string_view session_id);

    // Every row for `session_id`, newest first, capped at `limit` — the
    // `agentfs timeline`-equivalent. Refuses `limit <=
    // 0`, same "an empty window request is a caller bug" discipline
    // read_transcript_events_window's own limit check uses.
    [[nodiscard]] std::expected<std::vector<ToolCallRow>, Error> tool_call_timeline(
        Database& db, std::string_view session_id, std::int64_t limit);

    // The cross-session listing behind GET /api/tool-calls:
    // every tool_call row (newest first) whose name is in `names`, joined at
    // READ time to its agent_session (title, role) and workspace (slug). The
    // `result` column is never selected (ToolCallRow::result_json stays
    // empty) — a result can be arbitrarily large and the consumer only
    // highlights targets. A row whose session is gone (no agent_session
    // row) is dropped by the inner join: it has no workspace to be scoped to.
    struct ToolCallListFilter
    {
        // nullopt = no workspace narrowing at all (an admin's workspace=all);
        // an empty vector = the caller may see no workspace (matches nothing).
        std::optional<std::vector<std::int64_t>> workspace_ids;
        std::vector<std::string> names; // exact tool names; empty = match nothing
        std::string since;              // "" = no lower bound; else any SQLite datetime() input (UTC)
        std::int64_t limit{50};         // must be positive
    };

    struct ToolCallListRow
    {
        ToolCallRow call; // result_json always empty
        std::string session_title;
        std::string session_role;
        std::string workspace_slug;
    };

    [[nodiscard]] std::expected<std::vector<ToolCallListRow>, Error> tool_call_list(Database& db, const ToolCallListFilter& filter);

    struct ToolCallStat
    {
        std::string name;
        std::int64_t total{};          // COMPLETED calls only (completed_at IS NOT NULL) — an in-flight
                                        // row has no duration_ms yet, so it would skew avg_duration_ms
                                        // toward zero/NULL if counted here; same reasoning tool_call_
                                        // in_flight already treats completed_at IS NULL as a distinct state.
        std::int64_t failed{};         // subset of `total` where error IS NOT NULL
        double avg_duration_ms{};      // AVG(duration_ms) over the same `total` completed rows
    };

    // AVG(duration_ms)/failure-rate GROUP BY name, across the WHOLE
    // tool_call table (not scoped to one session_id — this is fleet-wide
    // per-tool analytics, the agentfs-inspired "which tool is slow/
    // unreliable across everything this instance has done" question, not
    // the per-session in-flight check). Ordered by `total` DESC (the
    // tools with the most completed calls first) then `name` ASC for a
    // stable tie-break — a CLI/route consumer wants "the tools that
    // matter most" at the top, not alphabetical noise.
    //
    // DELIBERATELY NOT wired into any polled route — a
    // per-row/aggregate enrichment added to GET /api/agent-sessions?
    // workspace=all once slowed it badly under dispatch_mutex_ and
    // blocked launches machine-wide. This function itself has no opinion
    // about dispatch_mutex_ — it's a plain query against an already-open
    // Database, same as every other Storage::*Store function — the
    // CALLER (AdminCli.cpp's run_tool_call_stats, an offline `kaarne
    // --tool-call-stats` subcommand that never runs inside the daemon
    // process at all, so there is no dispatch_mutex_ in its call graph to
    // begin with) is what keeps this off the request path. See
    // AdminCli.hpp's own comment on run_tool_call_stats for the full
    // reasoning and the alternative surface this deliberately was NOT
    // built as (a dedicated HTTP route).
    [[nodiscard]] std::expected<std::vector<ToolCallStat>, Error> tool_call_stats(Database& db);

    // Moved from Mcp/AgentSessionToolCall.cpp:
    // whole seconds from the stored "YYYY-MM-DD HH:MM:SS" `timestamp` to now,
    // by SQLite's julianday arithmetic (the same idiom RunnerStore uses).
    [[nodiscard]] std::expected<std::int64_t, Error> seconds_since_timestamp(Database& db, std::string_view timestamp);

    // What tool_call_in_flight
    // (newest open row) and tool_call_timeline(.., 1) (newest row of any kind) answer
    // for ONE session, answered for a whole set of sessions with two statements per
    // chunk of kSessionIdChunk ids (never one per session). Same ordering as those
    // two reads (started_at DESC, id DESC). A session with no `newest` has no
    // tool_call row at all (ToolCallSessionState::no_rows); `newest` set and `open`
    // unset is idle; `open` set is in flight, `open_elapsed_sec` being the same
    // whole seconds (now minus started_at) seconds_since_timestamp gives for its
    // started_at. `result_json` of both rows is left empty (never loaded).
    struct ToolCallLastCalls
    {
        std::optional<ToolCallRow> open;
        std::int64_t open_elapsed_sec{};
        std::optional<ToolCallRow> newest;
    };

    // Ids per statement; a set larger than this runs in ceil(n / this) chunks.
    inline constexpr std::size_t kSessionIdChunk = 400;

    // Every id of `session_ids` is a key of the result (a session with no rows maps to
    // an all-empty ToolCallLastCalls).
    [[nodiscard]] std::expected<std::unordered_map<std::string, ToolCallLastCalls>, Error> tool_call_last_calls_for_sessions(
        Database& db, const std::vector<std::string>& session_ids);

    // seconds_since_timestamp for many timestamps in one statement per chunk of
    // kSessionIdChunk; the result is index-aligned with `timestamps`.
    [[nodiscard]] std::expected<std::vector<std::int64_t>, Error> seconds_since_timestamps(
        Database& db, const std::vector<std::string>& timestamps);
} // namespace kaarne::Storage
