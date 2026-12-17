// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// per-session model usage on the board.
//
// SOURCE: the child's own stream-json stdout, at the one convergence point
// every transport already reaches — Storage::append_transcript_event
// (TranscriptStore.cpp), right after ingest_tool_call_events (see
// ToolCallIngest.hpp's header for why that is the single hook). No
// transcript file under the user's profile is read and no watcher exists.
//
// WHAT IS COUNTED: every `"type":"assistant"` line carrying
// `message.usage` (the claude-code harness emits one line per content
// block, each repeating the SAME message id and usage — so usage is keyed
// by message id: a repeat adds only the per-field growth over what that id
// already contributed, never the whole usage twice). `turns` is the number
// of distinct model API calls (distinct message ids) — NOT
// agent_session.turn_count, which counts closed user turns. The context
// size is the newest main-thread message's input + cache-creation +
// cache-read tokens (a sub-agent line — non-null parent_tool_use_id —
// still adds to the cumulative counters but never sets the context size).
// A harness that emits no such lines (codex, ...) leaves every counter 0.
//
// OUTPUT TOKENS: an assistant line's `output_tokens` is only
// the message_start snapshot (the line is written when its content block
// closes, before the API's final message_delta), so the per-message sum is
// ~30x low. The turn's `"type":"result"` line carries the real per-turn
// `usage.output_tokens`; the shortfall against what that turn's assistant
// lines contributed is added when the result is seen. input / cache_creation
// / cache_read are already exact on the assistant lines.
//
// COALESCED FLUSH: counts accumulate in memory per session (own mutex,
// never Server::dispatch_mutex_, never AgentSessionRegistry — this runs on
// the WriteQueue's writer thread inside append_transcript_event's own
// job). One `x = x + ?` UPDATE of agent_session writes them out when (a) a
// `"type":"result"` line closes a turn, (b) a later chunk arrives at least
// kUsageFlushIntervalMs after the last flush, or (c) the session reaches a
// terminal status (update_agent_session calls flush_session_usage). Never
// one write per event. A daemon crash loses at most the unflushed tail
// (< kUsageFlushIntervalMs of one turn); the id-dedupe window is in memory
// too, so a message whose block lines straddle a restart can be counted
// twice for that one message.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <string_view>

namespace kaarne::Storage
{
    inline constexpr std::int64_t kUsageFlushIntervalMs = 10'000;

    // Called by append_transcript_event with the SAME bytes it just
    // inserted. Best-effort: a flush failure keeps the pending deltas for
    // the next attempt and never fails the append.
    void ingest_usage_events(Database& db, std::string_view session_id, std::string_view body);

    // Writes out whatever is pending for `session_id` now (a no-op success
    // when nothing is). `forget` drops the session's in-memory state after
    // a successful flush (terminal status: no more lines are expected).
    [[nodiscard]] std::expected<void, Error> flush_session_usage(Database& db, std::string_view session_id, bool forget);

    // Test seam: the millisecond clock the flush interval is measured on.
    // An empty function restores the real (steady) clock.
    void set_usage_clock_for_testing(std::function<std::int64_t()> now_ms);

    // Test seam: drops every session's in-memory usage state (buffers,
    // dedupe window, pending deltas) — a test's own isolation, since this
    // state is process-wide like ToolCallIngest's.
    void reset_usage_ingest_for_testing();
} // namespace kaarne::Storage
