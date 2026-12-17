// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// add_tool_call_fields is shared here (not private to
// Tools/ToolsOrchestrator.cpp), same precedent as parse_turns_from_window in
// TranscriptParsing.hpp, so GET /api/agent-sessions[/:id] (ApiRoutes.cpp's
// agent_session_row_json/agent_session_rows_json call sites) can derive
// the EXACT SAME lastToolCall/inToolForSec/stuckHint fields
// orchestrator(action="get"|"sessions") already carries, instead of
// growing a second, independently-drifting copy of the transcript scan.
//
// Unlike iso_or_null/wait_status_json (deliberately duplicated per file,
// "five lines isn't worth a header" — see their own comments), this one
// is NOT a five-line helper: find_last_tool_call_span's NDJSON reassembly
// and stuck-threshold logic is exactly the kind of thing that's cheap to
// fork and expensive to notice has forked, which is why it is shared
// instead.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

namespace kaarne::Mcp
{
    // Bounded tail windows for the "last tool call" scan below — same
    // "generous, fixed bound, never a full replay" reasoning as kMaxRawRows
    // elsewhere (transcript/changes/summary): agent_transcript_event_
    // session_idx (Schema.cpp) makes an "ORDER BY event_id DESC LIMIT"
    // query cheap (an index seek bounded by LIMIT) regardless of a
    // session's total row count. A single-session read (orchestrator(get),
    // GET /api/agent-sessions/:id) affords the fuller window;
    // a LIST call site repeats this per row and uses the smaller one to
    // keep the aggregate cost down for a many-session board — GET
    // /api/agent-sessions[?workspace=all] reuses this exact same
    // kToolCallListWindowRows value orchestrator(action="sessions") already
    // uses, not a separate/looser budget of its own.
    inline constexpr std::int64_t kToolCallGetWindowRows = 4000;
    inline constexpr std::int64_t kToolCallListWindowRows = 200;

    // Assembles lastToolCall/inToolForSec/stuckHint onto `out` for one
    // session — shared by every caller (orchestrator(action="get"|
    // "sessions"), GET /api/agent-sessions[/:id]) so the MCP and HTTP JSON
    // derive the three fields identically instead of growing independently
    // -drifting copies. `window_rows` is the caller's own choice of
    // kToolCallGetWindowRows (one session) or kToolCallListWindowRows
    // (per-row, in a list).
    //
    // Tries Storage::tool_call_in_flight FIRST (an indexed row read):
    // Storage::ToolCallSessionState::in_flight/idle both take the
    // fast path (a single row for in_flight, Storage::tool_call_timeline's
    // newest row for idle), never touching read_transcript_events_window
    // at all. Only ToolCallSessionState::no_rows — a session with no
    // tool_call rows whatsoever (pre-migration) — falls
    // through to find_last_tool_call_span's transcript-window rescan
    // below, exactly as this function worked before the fast path. The
    // output JSON contract (lastToolCall/inToolForSec/stuckHint) is
    // byte-identical regardless of which path produced it — no caller
    // needs its own code to change.
    //
    // This function must not take an `Orchestrator::AgentSessionRegistry&`
    // and call `registry.wait_status(session_id)` itself (inside
    // stuck_hint_json, AgentSessionToolCall.cpp) to decide the
    // "orchestrator(wait) past its own deadline" half of `stuckHint`. That
    // read would risk an AB-BA deadlock: the board-list
    // route (ApiRoutes.cpp) runs this function INSIDE a write_queue job —
    // i.e. on the single writer thread — and a registry call from there
    // can block on AgentSessionRegistry::mutex_ while a DIFFERENT thread
    // (the background transcript drain) holds that same mutex_ across its
    // own write_queue.submit().get() call (draining a session's
    // mailbox-backed FollowUpQueue) — the writer thread can never finish
    // that submitted job because IT is the writer thread, wedged waiting
    // on the mutex_ the drain needs to finish before it can release. So
    // the registry is not in this function's signature:
    // `wait_deadline_passed` is a plain bool the CALLER resolves via
    // `registry.wait_status(session_id)` on its own thread, BEFORE
    // entering any write_queue job — see every call site (ApiRoutes.cpp's
    // list/by-id routes, ToolsOrchestrator.cpp's sessions/get actions) for
    // the same "resolve registry inputs first, pass plain data into the
    // job" split. This function (and everything it calls) touches
    // only `db` and plain data — safe to run on the writer thread, or
    // anywhere else, unconditionally.
    [[nodiscard]] std::expected<void, Error> add_tool_call_fields(
        Storage::Database& db, const std::string& session_id, std::int64_t window_rows, nlohmann::json& out,
        bool wait_deadline_passed);

    // add_tool_call_fields for a whole set of
    // sessions, with the SAME resulting JSON per session byte for byte, but a bounded number of
    // statements (two for the open/newest tool_call rows, two more only for sessions with no
    // tool_call row at all, one more only when one of those has a still-open span -- each per
    // chunk of Storage::kSessionIdChunk ids) instead of up to three per session. The same
    // writer-thread rules apply: `db` and plain data only (the caller resolves
    // `wait_deadline_passed` first, per target).
    struct ToolCallFieldsTarget
    {
        std::string session_id;
        bool wait_deadline_passed = false;
        nlohmann::json* out = nullptr;
    };
    [[nodiscard]] std::expected<void, Error> add_tool_call_fields_batch(
        Storage::Database& db, const std::vector<ToolCallFieldsTarget>& targets, std::int64_t window_rows);

    // The ONE shared "YYYY-MM-DD HH:MM:SS" (SQLite's
    // datetime('now'), UTC but with no zone marker at all) -> ISO-8601 UTC
    // (trailing 'Z') conversion for every tool-call timestamp this server
    // emits as JSON, full stop. Previously each emitting call site
    // either carried its own private copy of this exact swap (this file's
    // own former anonymous-namespace iso_or_null) or, worse, carried NO
    // swap at all and handed the bare SQLite string straight to
    // nlohmann::json — ApiRoutes.cpp's GET /api/agent-sessions/:id/tool-calls
    // (startedAt/completedAt) and ToolsOrchestrator.cpp's own
    // recentToolCalls summary (startedAt) both did this. A bare
    // "YYYY-MM-DD HH:MM:SS" handed to a browser's `new Date(...)` parses as
    // LOCAL time, not UTC — on a UTC+3 machine a row inserted seconds ago
    // reads three hours in the past once the client converts it back. Every
    // tool-call-timestamp-emitting path (this file's own lastToolCall
    // startedAt/endedAt, the two bare sites named above) now routes through
    // this single function instead of re-deriving or skipping the swap.
    // Empty in -> JSON null (a still-open call's completed_at, or an
    // untracked/pre-migration field) — same "honest absence" contract the
    // old per-file copies already had.
    [[nodiscard]] nlohmann::json tool_call_timestamp_json(std::string stored);

    // Test-only seams — same shape as Build::background_build_profile_refresh_count_for_test/
    // Build::slow_secondary_scan_for_test (BuildProfileDetector.hpp).
    // Counts every add_tool_call_fields invocation regardless of which
    // internal path (ToolCallStore fast path or transcript fallback)
    // actually ran — counting invocations of THIS function is
    // the cheapest, most direct way for a scale test to assert "the
    // skip actually bounded I/O to O(running sessions), not
    // O(all-time session count)" without instrumenting Storage:: itself.
    void reset_add_tool_call_fields_call_count_for_test();
    [[nodiscard]] int add_tool_call_fields_call_count_for_test();

    // A SEPARATE, narrower counter than the one
    // above: increments only when add_tool_call_fields actually falls
    // through to the transcript-window rescan (read_transcript_events_
    // window), i.e. only for a ToolCallSessionState::no_rows session. A
    // test seeding rows purely via the ingest path can assert this stays
    // at 0 while add_tool_call_fields_call_count_for_test() above still
    // moved — proof the fast path actually took over, not just that the
    // function ran.
    void reset_add_tool_call_fields_transcript_fallback_count_for_test();
    [[nodiscard]] int add_tool_call_fields_transcript_fallback_count_for_test();

    // Injects a fixed sleep INSIDE add_tool_call_fields (after its own real
    // DB read, mirroring Build::slow_secondary_scan_for_test's placement)
    // so a DispatchMutexProbe-based test can prove a real, slow enrichment
    // pass releases dispatch_mutex_/deps.dispatch_mutex_held_by_caller for
    // its own duration instead of holding it — off by default, zero cost
    // in production. Placed right after Storage::
    // tool_call_in_flight, now the FIRST real DB op this function does on
    // every path (fast or fallback), so this still fires regardless of
    // which path a given session takes.
    void set_slow_add_tool_call_fields_for_test(bool slow);
} // namespace kaarne::Mcp
