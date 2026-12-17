// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The STATEFUL, INCREMENTAL sibling to kaarne::Mcp::find_last_tool_call_span
// (AgentSessionToolCall.cpp): that function rescans a whole
// transcript WINDOW fresh on every read (4000/200 rows). This module runs once per REAL Storage::
// append_transcript_event call (TranscriptStore.cpp) — the single
// confirmed convergence point BOTH transports reach (local SSE/background
// drain via ToolsOrchestrator.cpp's persist_session_output_chunk; the
// external /relay HTTP route, ApiRoutes.cpp) — and mutates a small
// per-session_id in-memory buffer instead of rescanning history.
//
// WHY HERE, NOT A SECOND HOOK: no other convergence point exists, and Kaarne does not instrument the
// harness's own tool dispatch (.claude/settings.json's nudge hooks fire
// inside the HARNESS process and never reach the daemon as structured
// events). append_transcript_event is reached by every call site that
// exists today (ToolsOrchestrator.cpp :3020/:3141/:5548/persist_session_
// output_chunk/:5870/:6023/:6072; ApiRoutes.cpp's /relay route, its
// drain-before-erase path, and its interrupt echo) with no exceptions —
// wiring INSIDE append_transcript_event itself, rather than adding a
// wrapper every call site would need to switch to, keeps this a true
// single hook with zero call-site changes anywhere.
//
// STATE SHAPE: same precedent ToolsOrchestrator.cpp's own
// take_or_mark_in_flight_pending_unpersisted_output established for
// cross-append state — an in-memory, per-process-lifetime, per-session_id
// map guarded by ITS OWN mutex, never Server::dispatch_mutex_. Every real
// call site into append_transcript_event already runs on Storage::
// WriteQueue's single writer jthread (WriteQueue.hpp's own header
// comment: one real thread owns the Database and runs jobs sequentially),
// so in PRODUCTION this state is never touched by two threads at once —
// the mutex exists purely so a unit test calling ingest_tool_call_events
// directly, off that thread, isn't a silent data race, same reasoning
// take_or_mark_in_flight_pending_unpersisted_output's own header comment
// gives for its identically-shaped mutex.
//
// DETECTION RULES: a tool_use content block WITH an id opens a call; calls
// may be open several at a time (parallel tool_use blocks, each usually its
// own assistant line). The harness's "user" tool_result echo completes the
// open call whose tool_use_id matches the block's own tool_use_id, with the
// REAL result/error payload -- results may arrive in any order, and a
// result naming no open call is ignored, never attached to another call
// (a block with no tool_use_id at all falls back to the sole open call,
// only when exactly one is open). The remaining triggers (a text block /
// the user's own message / a "result" line / a tool_use WITHOUT an id,
// which cannot be paired later and so keeps find_last_tool_call_span's
// single-slot "another tool_use closes the open one" rule) close every
// open call with no payload (same reason find_last_tool_call_span never
// captures one for them either) — closing with an empty, non-error result
// is still an honest completion: the row's completed_at IS the truth here
// (something else undeniably started after it), not a claim about what
// the tool call returned.
//
// STATEFUL REASSEMBLY: append_transcript_event's own `body` is a raw byte
// chunk, NOT aligned to NDJSON line boundaries (transcript_store_test.cpp
// :127-129 proves a chunk can split mid-line). Each session_id's own
// trailing partial line carries into the NEXT ingest_tool_call_events call
// via the buffer this module owns — same byte-dumb "leave the trailing
// partial line unflushed" discipline find_last_tool_call_span/
// parse_turns_from_window already use for a full-window rescan, just
// carried incrementally instead of re-walked from position 0 every time.
//
// IDEMPOTENCY / FAILURE MODE: this hooks the WRITE path only — read_
// transcript_events/_window never call into this module, so a read can
// never double-persist a tool_call row. Each REAL append_transcript_event
// call processes exactly its own new bytes once (the buffer only ever
// grows from the tail and is trimmed as lines are consumed), so two calls
// that happen to carry byte-for-byte identical content are NOT
// deduplicated (there is no content-hash dedup here, by design) — each
// produces its own tool_call row(s), exactly as if two genuinely different
// tool calls had happened (see tests/tool_call_ingest_test.cpp's own
// idempotency case, which proves the SECOND identical append yields
// exactly one MORE row, not a triple/quadruple count from a buggy re-scan
// of already-consumed bytes). A daemon crash mid-call simply leaves that
// one row's completed_at NULL forever — this module never tries to
// recover in-flight state from the database on restart, so a session's
// in-memory buffer/open-call bookkeeping starts empty again. That NULL
// row is exactly Storage::tool_call_in_flight's own "stuck" signal — the
// same honest-degradation shape the transcript layer's own fallback-to-
// full-rescan already has for pre-migration sessions.
//
// COST: ingest_tool_call_events only runs from inside a call already
// executing off Server::dispatch_mutex_ (see the header comment above) —
// this module never acquires that lock itself and adds no new time under
// it.

#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <string_view>

namespace kaarne::Storage
{
    // Generous bound on the calls one session may hold open at once (parallel
    // tool_use blocks that have not been answered yet). Beyond it the OLDEST
    // open call is completed with no captured result and forgotten. A tool_use
    // re-sent with an id that is already open is ignored (no second row).
    inline constexpr std::size_t kMaxOpenToolCallsPerSession = 256;

    // Called by append_transcript_event (TranscriptStore.cpp), AFTER the
    // raw chunk has already been durably inserted into
    // agent_transcript_event — `body` is the SAME bytes just appended, not
    // the session's whole history. Best-effort: any ToolCallStore failure
    // is swallowed here, never propagated — a tool-call-ingest failure
    // must never fail the transcript append itself (the durable,
    // replayable record this derives from; this does NOT
    // replace TranscriptStore).
    void ingest_tool_call_events(Database& db, std::string_view session_id, std::string_view body);
} // namespace kaarne::Storage
