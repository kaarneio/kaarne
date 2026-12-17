// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The agent_session.turn_count/tool_call_count/files_touched columns are
// REAL incremental counters, bumped right here at drain time by whichever
// call site just persisted a new transcript chunk (today: the SSE relay's
// GET /api/agent-sessions/:id/events route, ApiRoutes.cpp), never
// recomputed by an on-demand full rescan (the rejected alternative).
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include "kaarne/Storage/TranscriptEvents.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    // Reads agent_session.counters_synced_event_id (the cursor: "every
    // agent_transcript_event row through here is already accounted for"),
    // fetches only the rows AFTER it (Storage::read_transcript_events,
    // never a since=0 full replay once a session has synced at least
    // once), and feeds them through kaarne::Mcp::parse_turns_from_window —
    // the SAME reassembly TranscriptParsing.cpp's own three MCP-tool
    // callers and the outline route use, so the live counters and a
    // human-facing read of the same material can never silently disagree
    // on what counts as a turn or a tool call.
    //
    // Cursor movement is NOT "always advance to the newest row" — a turn
    // spanning more than one drain tick (very ordinary: ticks land every
    // ~200ms, a real turn often takes seconds) must not be counted twice
    // just because it was PARTIALLY visible on an earlier tick. Only
    // CLOSED turns (ParsedTurn::end_event_id != 0, i.e. a real
    // "type":"result" line was seen) are counted at all; the cursor
    // advances past a closed turn's own end_event_id, but REWINDS to just
    // before a still-open trailing turn's own start_event_id — so the
    // NEXT call re-reads that turn's earlier lines too, from scratch,
    // rather than silently losing them. This is a bytes-since-cursor
    // window, not a byte-for-byte reassembly buffer carried across calls
    // (contrast FollowUpQueue's own buffer_/try_capture_external_session_
    // id's own scan buf) — deliberately: it survives a kaarned restart
    // (the cursor is a persisted column, not in-memory state), at the cost
    // of occasionally re-scanning a few KB of a still-open turn's content
    // more than once, never the session's whole history.
    //
    // A tool_use block's file_path is only counted once it belongs to a
    // CLOSED turn too (same reasoning: counting it the moment it's seen,
    // before the turn closes, would double-count it once the cursor
    // later rewinds back over the same bytes to pick up the rest of that
    // still-open turn).
    //
    // No-op (still success) for an unknown session_id, or when nothing new
    // has landed since the last sync — both ordinary, not error, outcomes.
    // Best-effort tier: propagates a genuine Storage error (a caller logs
    // it, same as every other drain-tick persistence call), never throws.
    //
    // `db` still serves the two
    // reads above (get_agent_session, read_transcript_events) — reads stay
    // direct. The one write,
    // Storage::bump_agent_session_counters (an RW-hybrid: it reads and then
    // writes), now routes through `write_queue` as a single submit() job —
    // its own internal read-then-write stays whole inside that one job,
    // same as the function it's called from already keeps this call as its
    // own single Storage:: call.
    //
    // Now composed from the three pieces below (read ->
    // pure compute -> compare-and-swap apply); observable behaviour for
    // this function's existing callers (get/transcript/changes/summary's
    // drain wrapper in ToolsOrchestrator.cpp, the SSE tick in
    // ApiRoutes.cpp) is unchanged except that the bump is now refused when
    // another sync already moved the cursor since this one read it (see
    // apply_counters_delta).
    [[nodiscard]] std::expected<void, Error> sync_agent_session_counters(
        Storage::Database& db, Storage::WriteQueue& write_queue, const std::string& session_id);

    // ---- The same sync, split so
    // it can run with dispatch_mutex_ RELEASED (orchestrator(action=wait),
    // which cannot use the monolithic function above because it
    // reads and re-parses a still-open turn in
    // full, straight off `db`, under whatever lock its caller holds).

    // What the two reads return: the session's persisted cursor and every
    // transcript row after it. `session_found` false = unknown session.
    struct CountersWindow
    {
        bool session_found = false;
        std::int64_t cursor = 0;
        std::vector<Storage::TranscriptEventRow> rows;
    };

    // The two reads (get_agent_session + read_transcript_events since the
    // cursor), nothing else — meant to run as ONE write_queue job (or
    // directly on a caller's own connection, as sync_agent_session_counters
    // does), so the cursor and the rows come from one consistent view.
    [[nodiscard]] std::expected<CountersWindow, Error> read_counters_window(
        Storage::Database& db, const std::string& session_id);

    // What a window adds to the counters. `from_cursor` is the cursor the
    // window was read at — apply_counters_delta's compare-and-swap key.
    struct CountersDelta
    {
        std::int64_t from_cursor = 0;
        std::int64_t next_cursor = 0;
        std::int64_t turn_delta = 0;
        std::int64_t tool_call_delta = 0;
        std::vector<std::string> new_file_paths;
        // The subset of new_file_paths a writing call named (Write/Edit/MultiEdit/NotebookEdit).
        std::vector<std::string> written_file_paths;

        // Nothing to persist (no closed turn, cursor unmoved).
        [[nodiscard]] bool empty() const
        {
            return turn_delta == 0 && tool_call_delta == 0 && new_file_paths.empty() && next_cursor == from_cursor;
        }
    };

    // PURE: no I/O, no locks, no shared state — the parse_turns_from_window
    // pass plus the closed-turn/rewind cursor rule described above. Safe
    // to run on any thread with nothing held.
    [[nodiscard]] CountersDelta compute_counters_delta(std::int64_t cursor, const std::vector<Storage::TranscriptEventRow>& rows);

    // Compare-and-swap write, meant to run as ONE write_queue job: re-reads
    // agent_session.counters_synced_event_id and calls
    // Storage::bump_agent_session_counters ONLY if it still equals
    // delta.from_cursor. Returns true when applied, false when refused (the
    // cursor moved: another sync already counted this window — the caller
    // just re-reads next time) or the session is gone. This replaces the
    // serialisation dispatch_mutex_ used to give concurrent syncs for free:
    // every bump runs on the single writer thread, so an unlocked wait-loop
    // sync racing a locked get/SSE sync can never count one turn twice.
    // The cursor only ever moves forward (next_cursor >= from_cursor, and
    // strictly forward whenever a delta is non-zero), so no ABA.
    [[nodiscard]] std::expected<bool, Error> apply_counters_delta(
        Storage::Database& db, const std::string& session_id, const CountersDelta& delta);

    // Per-caller, per-session incremental state for
    // sync_agent_session_counters_unlocked. Lives as long as the caller's
    // own polling loop (one orchestrator(wait) call); never shared.
    struct CountersProbe
    {
        bool primed = false;               // a full sync has run once for this caller
        std::int64_t probed_through = 0;   // every row <= this has been scanned for a close marker
        std::string tail;                  // last few bytes of those rows (a marker split across two chunks)
    };

    // The literals a turn-closing line carries: parse_turns_from_window
    // (TranscriptParsing.cpp) closes a turn on a Claude line whose top-level
    // "type" is "result", or on a kaarne_event
    // turn_end line (Storage/TranscriptEvents::turn_end_closes_turn). A
    // JSON-escaped occurrence inside a string (\"result\") never matches
    // because of the backslash. A false positive only costs one full sync.
    inline constexpr std::string_view kTurnCloseMarker = Storage::TranscriptEvents::kClaudeTurnCloseMarker;
    inline constexpr std::string_view kKaarneTurnCloseMarker = Storage::TranscriptEvents::kKaarneTurnEndMarker;

    // PURE: feeds rows (ascending event_id, all > probe.probed_through)
    // into the probe and says whether any of them — including a marker
    // split across the previous tail and this batch — contains
    // kTurnCloseMarker or kKaarneTurnCloseMarker. Only an occurrence that
    // reaches into this batch counts (one lying wholly inside the carried
    // tail was already reported by the previous call). Advances
    // probed_through/tail.
    [[nodiscard]] bool probe_for_turn_close(CountersProbe& probe, const std::vector<Storage::TranscriptEventRow>& rows);

    // The lock-free sync for a polling caller that holds NO database handle
    // of its own and must not block dispatch_mutex_ (the caller releases it
    // around this call — UnlockForSlowIo in orchestrator(wait)). Every DB
    // touch is a write_queue.submit(...).get() on Storage only (never
    // AgentSessionRegistry); the parse runs on the calling thread.
    // Bounded per call: the FIRST call for a probe does one full catch-up
    // sync (read_counters_window -> compute -> apply); every later call
    // reads only rows newer than probe.probed_through and re-runs the full
    // sync only if those new rows contain a turn-close marker — no new
    // close, no possible counter change, no parse. A refused CAS (another
    // sync won the race) is success: that sync counted the same turns.
    [[nodiscard]] std::expected<void, Error> sync_agent_session_counters_unlocked(
        Storage::WriteQueue& write_queue, const std::string& session_id, CountersProbe& probe);

    // One full, queue-ORDERED catch-up sync — the window read
    // and the compare-and-swap apply both run as write_queue jobs (the parse
    // on the calling thread), so the read sees every job queued before this
    // call. GET .../events' close path runs it right after drain_barrier():
    // its tick-time sync reads on the dispatch connection right after a
    // fire-and-forget chunk persist and can miss that chunk, and nothing
    // re-syncs after the last chunk. Re-runs only while the CAS is refused
    // (another sync committed in between; the re-read is ordered after it),
    // bounded. Caller holds NO dispatch_mutex_ (it blocks on the writer).
    [[nodiscard]] std::expected<void, Error> sync_agent_session_counters_via_queue(
        Storage::WriteQueue& write_queue, const std::string& session_id);
} // namespace kaarne::Mcp
