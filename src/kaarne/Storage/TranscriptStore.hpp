// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// One row per raw stdout chunk
// drained from a live Orchestrator::AgentProcess, keyed by the session id
// Orchestrator::AgentSessionRegistry hands out. Append-only, same shape
// discipline as journal/journal_entry (JournalStore.hpp's own header
// comment: many timestamped rows accumulate under one subject over time,
// none of them ever superseded, edited, or deleted) — append_transcript_event
// is the only write in this file, there is no update/delete anywhere.
//
// event_id is a plain INTEGER PRIMARY KEY (SQLite's own rowid alias), not
// a random hex id like journal_entry's own entry_id — it doubles as the
// SSE relay's resume cursor ("replay everything since N"), which a random
// id can't give without a second ordering column. rowid already IS that
// column: strictly increasing for an INSERT-only table that never deletes
// (Schema.cpp's own agent_transcript_event comment), so "give me
// everything with event_id > cursor" is a correct, gap-free tail with no
// extra bookkeeping.
//
// `body` round-trips as raw bytes (Statement::bind_blob/column_blob) — a
// spawned agent's stdout is arbitrary process output, not validated UTF-8
// the way user-authored memory/journal text is (see ApiRoutes.cpp's own
// is_valid_utf8 gate, which exists for exactly the content this table
// must NOT reject at write time).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp" // ClaudeApiErrorFacts carries an ApiError

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct TranscriptEventRow
    {
        std::int64_t event_id{};
        std::string session_id;
        std::string body;
        std::string created_at;
    };

    // Appends one chunk for `session_id`, returning the new row's event_id
    // — the cursor a caller passes back to read_transcript_events to
    // resume right after this point. Refuses an empty session_id or body
    // (same discipline as JournalStore::append_entry) — the drain call
    // site's own job is to skip calling this at all when
    // AgentProcess::read_output() came back empty ("nothing new yet", not
    // a row worth writing).
    //
    // This is also the ONE
    // hook point Storage::ToolCallIngest wires into: after the raw chunk
    // above is durably committed, this function feeds `body` into
    // Storage::ingest_tool_call_events (ToolCallIngest.hpp/.cpp) for
    // stateful, incremental tool_call row bookkeeping. Both transports
    // that reach this function reach that ingest identically — see
    // ToolCallIngest.hpp's own header comment for the full design and why
    // this is the single confirmed convergence point, not a second hook.
    //
    // Called inside a caller's
    // transaction, this returns kErrorTransactionRolledBack (Database.hpp)
    // when that transaction is gone after this call's own writes -- one of
    // the best-effort derived-index writes above failed with IOERR/FULL/
    // NOMEM, the failure is swallowed there, and SQLite rolled the whole
    // transaction back on its own. Returning at once means the caller runs
    // nothing else in autocommit and commits nothing: re-running the whole
    // transaction later appends every chunk exactly once.
    [[nodiscard]] std::expected<std::int64_t, Error> append_transcript_event(
        Database& db, std::string_view session_id, std::string_view body);

    // test-only fault seam for append_transcript_event (no
    // production caller sets it; an empty function clears it). Called on the
    // thread that runs the append (the writer thread for a WriteQueue job):
    //   BeforeInsert: a returned Error is returned as the append's own result
    //                 and nothing is written (the INSERT failing, e.g. IOERR).
    //   AfterInsert:  runs after the row was inserted, where the derived-index
    //                 writes run; its result is ignored, exactly as those
    //                 writes' failures are. A hook may ROLLBACK the caller's
    //                 transaction here to reproduce SQLite's automatic
    //                 rollback after a swallowed IOERR.
    enum class TranscriptAppendFaultPoint
    {
        BeforeInsert,
        AfterInsert,
    };
    using TranscriptAppendFaultHook =
        std::function<std::optional<Error>(Database& db, std::string_view session_id, TranscriptAppendFaultPoint point)>;
    void set_transcript_append_fault_hook_for_testing(TranscriptAppendFaultHook hook);

    // Every row for `session_id` with event_id > `since_event_id`, oldest
    // first. `since_event_id = 0` replays the session's entire persisted
    // history — event_id is a rowid alias, always >= 1, so 0 can never
    // collide with a real row.
    [[nodiscard]] std::expected<std::vector<TranscriptEventRow>, Error> read_transcript_events(
        Database& db, std::string_view session_id, std::int64_t since_event_id);

    // A bounded window of
    // the MOST RECENT rows at or before a cursor, walking backward from the
    // tail, for the tail-first session open + scroll-up backfill design.
    // Rows come back oldest-first (ascending event_id, same
    // ordering read_transcript_events hands out) so a caller renders them
    // in arrival order without re-sorting; `has_more` says whether older
    // rows exist BEFORE the window, i.e. whether another backfill fetch
    // would return anything.
    //
    // Window boundaries are ROW boundaries, which are raw stdout-chunk
    // boundaries (see this file's header comment) — the oldest chunk in a
    // window can begin mid-NDJSON-line. Deliberately NOT compensated for
    // here: this layer stays byte-dumb about the harness's framing, and
    // the frontend's line-reassembly buffer handles it (headRemainder).
    struct TranscriptWindow
    {
        std::vector<TranscriptEventRow> rows; // ascending event_id
        bool has_more{};                      // older rows exist before rows.front()
    };

    // `before_event_id <= 0` means "from the tail" (the newest `limit`
    // rows) — mirroring read_transcript_events' "0 can never collide with
    // a real rowid" convention from the other direction. A positive cursor
    // returns the newest `limit` rows strictly BELOW it, so a backfill
    // walk passes the previous window's oldest event_id and never sees a
    // row twice. Refuses `limit <= 0` (an empty window request is a caller
    // bug, not a real question — same refuse-don't-guess discipline as
    // append_transcript_event's empty-argument checks).
    [[nodiscard]] std::expected<TranscriptWindow, Error> read_transcript_events_window(
        Database& db, std::string_view session_id, std::int64_t before_event_id, std::int64_t limit);

    // read_transcript_events_window(
    // session, 0, limit).rows for a whole set of sessions: the newest `limit` rows of each,
    // ascending, in two statements per chunk of ids (the per-session cutoff event_id, then
    // the rows at or above their cutoffs) instead of one read per session. Every id is a key
    // of the result (a session with no rows maps to an empty vector). `limit` must be positive.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<TranscriptEventRow>>, Error> read_transcript_event_tails(
        Database& db, const std::vector<std::string>& session_ids, std::int64_t limit);

    // "does this session have at least one persisted row"
    // without materializing any of them. GET /api/agent-sessions/:id/events
    // used to answer that question with a full read_transcript_events(...,
    // 0) call just to check .empty() on the result, which for a long-lived
    // session meant copying every stdout-chunk BLOB it ever produced, under
    // the process-wide dispatch mutex, before a single SSE byte went out.
    [[nodiscard]] std::expected<bool, Error> transcript_events_exist(
        Database& db, std::string_view session_id);

    // When the session's newest SUCCESSFUL turn ended (its
    // chunk's created_at): the one fact the wake's cache-TTL rule reads. Only the
    // newest kLastTurnRecentChunks chunks are walked, newest first, so a long
    // session costs a bounded index walk. nullopt = not found there, which a
    // caller must read as "unknown", never as "recent". A failed turn does not
    // count: it may never have reached the model, so it refreshed no cache.
    inline constexpr std::int64_t kLastTurnRecentChunks = 512;
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_last_turn_end_at(Database& db, std::string_view session_id);

    // The session's newest event id (0 = none yet): the baseline
    // transcript_turn_started_after is asked against.
    [[nodiscard]] std::expected<std::int64_t, Error> latest_transcript_event_id(Database& db, std::string_view session_id);

    // Has a model turn started in the rows after `after_event_id`?
    // Assistant output, a tool call or a turn outcome counts. The daemon's own
    // lines (kaarne_user_message, notes) and a harness's start-up lines (system
    // init, hooks) never do: those can all exist with no turn at all.
    [[nodiscard]] std::expected<bool, Error> transcript_turn_started_after(
        Database& db, std::string_view session_id, std::int64_t after_event_id);

    // The newest kaarne_context_note row
    // of the compact_* family (compact_requested / compact_deferred /
    // compact_done / compact_insufficient / compact_timeout) the rotation
    // driver wrote for `session_id`, or nullopt. The transcript note IS the
    // persisted record (no agent_session column): `orchestrator get` derives
    // lastCompaction from it. Only rows whose body is <= 4096 bytes are
    // examined (a note is one short NDJSON line; the length test never loads
    // an oversized chunk), newest first, so a never-compacted session costs
    // one index walk and a compacted one stops at the hit.
    [[nodiscard]] std::expected<std::optional<TranscriptEventRow>, Error> find_last_compaction_note(
        Database& db, std::string_view session_id);

    // The newest harness-error line (a
    // kaarne_event error /
    // error turn_end)
    // (a Codex turn the provider failed) among the session's most recent
    // transcript chunks, and nullopt once a LATER chunk holds a result line
    // (a later turn succeeded, so the failure is no longer the card's news).
    // `body` is the single NDJSON line, not the whole chunk. Only the newest
    // kRecentChunks chunks of at most kMaxChunkBytes are scanned, so a long
    // session costs a bounded index walk on every board refresh.
    // The line rules are TranscriptEvents::
    // line_is_harness_error / line_clears_harness_error, so a kaarne_event v1
    // `error` or error-outcome `turn_end` line counts too (cleared by a later
    // success/interrupted turn_end). `body` is still the raw line: a caller
    // reading a kaarne_event body decodes it with TranscriptEvents::decode_line.
    inline constexpr std::int64_t kHarnessErrorRecentChunks = 40;
    inline constexpr std::int64_t kHarnessErrorMaxChunkBytes = 65536;
    [[nodiscard]] std::expected<std::optional<TranscriptEventRow>, Error> find_last_harness_error(
        Database& db, std::string_view session_id);

    // Codex rows only (AgentSessionJson's codex
    // branch): the newest turn-outcome line among the same bounded recent
    // chunks find_last_harness_error scans. An outcome line is a "result"
    // line (the adapter's success / interrupted) or an error
    // line that ended a turn: subtype turn_failed, or process_exited /
    // transport_failed carrying a turnId. `body` is that single NDJSON line.
    // The rule is TranscriptEvents::
    // line_is_turn_outcome -- the Codex adapter now writes kaarne_event v1, so
    // any turn_end (success / error / interrupted) or an `error` with subtype
    // process_exited / transport_failed naming a turn is an outcome line too.
    // Decode `body` with TranscriptEvents::turn_outcome_of.
    [[nodiscard]] std::expected<std::optional<TranscriptEventRow>, Error> find_last_codex_turn_outcome(
        Database& db, std::string_view session_id);
    // A CLAUDE row's last turn when the harness gave up on a
    // model API error: the newest `result` line among the same bounded recent chunks find_last_harness_error scans,
    // when TranscriptEvents::api_error_of reads it as an API error. nullopt when the newest result line is a
    // normal turn (a later successful turn clears it, as line_clears_harness_error does) or no result is in range.
    // `retries_attempt`/`retries_max` come from the newest system/api_retry line of the SAME turn (between the
    // previous result line and this one), 0/0 when the turn had none. `created_at` is the result chunk's stamp.
    struct ClaudeApiErrorFacts
    {
        TranscriptEvents::ApiError error;
        std::int64_t retries_attempt = 0;
        std::int64_t retries_max = 0;
        std::string created_at;
    };
    [[nodiscard]] std::expected<std::optional<ClaudeApiErrorFacts>, Error> find_last_claude_api_error(
        Database& db, std::string_view session_id);

    // The board poll's batched read of the two above for a
    // set of sessions: per session, find_last_claude_api_error's answer and find_last_codex_turn_outcome's, in two
    // statements per 400 ids (read_transcript_event_tails' shape) instead of two scans per row. Every asked id
    // has an entry (both nullopt when its window holds nothing). The decisions run the same chunk scans as the
    // per-row reads, so each entry equals the per-row result.
    // `live_retry` is the newest system/api_retry line NEWER than the newest real result line --
    // the harness is retrying inside a running turn, nothing ended it yet (nullopt otherwise). Same scan, no new read.
    struct ClaudeLiveRetry
    {
        std::int64_t attempt = 0;
        std::int64_t max = 0;
    };
    struct ClaudeTurnFacts
    {
        std::optional<ClaudeApiErrorFacts> api_error;
        std::optional<TranscriptEventRow> turn_outcome;
        std::optional<ClaudeLiveRetry> live_retry;
    };
    [[nodiscard]] std::expected<std::unordered_map<std::string, ClaudeTurnFacts>, Error> find_claude_turn_facts_for_sessions(
        Database& db, const std::vector<std::string>& session_ids);
} // namespace kaarne::Storage
