// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// parse_turns_from_window
// LIFTED out of Mcp/Tools/ToolsOrchestrator.cpp (where it lived as an
// anonymous-namespace helper behind orchestrator(action="transcript"|
// "changes"|"summary")) so a second consumer — the new GET /api/agent-
// sessions/:id/outline HTTP route (ApiRoutes.cpp) — parses the SAME raw
// NDJSON reassembly identically, rather than growing its own
// independently-drifting copy. `kaarne::Mcp` (this file's namespace) is the
// shared parent of both `kaarne::Mcp::Tools` (the MCP tool) and Server's own
// route registration, so ordinary unqualified name lookup already resolves
// these names from within Tools:: without an explicit qualifier.
//
// Extended (this same task) beyond ToolsOrchestrator.cpp's original shape
// in two ways the outline route needs and the three original callers
// (transcript/changes/summary, unchanged behavior) simply ignore:
//   - ParsedTurn::tool_calls — every tool_use block seen in the turn, name
//     + optional file_path, in call order. transcript/changes/summary only
//     ever read `.lines`; touched_files (window-wide, deduped) is untouched.
//   - ParsedTurn::start_event_id/end_event_id/end_time — which persisted
//     TranscriptEventRow produced this turn's first line, and which one
//     produced the closing "type":"result" line (0/empty = never closed
//     within this window, i.e. a trailing in-flight turn). start/end_event_id
//     is what TranscriptCounters.cpp's cursor-rewind logic needs to avoid
//     double-counting a turn that spans more than one drain tick; end_time
//     is what the outline route uses to place a raised_by question into
//     whichever turn was in flight when it was raised (question rows carry
//     a timestamp, not an event_id, so that correlation has to be
//     timestamp-based).
#include "kaarne/Storage/TranscriptStore.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    // One tool_use block: `tool` is the block's own `name` (e.g. "Edit",
    // "Read", "Bash"); `file_path` is `input.file_path` when present and
    // non-empty, else empty — not every tool names a file (Bash, Grep
    // without a path argument, etc).
    struct ToolCallInfo
    {
        std::string tool;
        std::string file_path;
        // Every path the call changed when the harness names more than one (a Codex
        // fileChange lists them all; file_path is the first). Empty for a Claude tool call.
        std::vector<std::string> paths;
    };

    // Does a call to `tool` WRITE the file it names? Write, Edit,
    // MultiEdit and NotebookEdit do; Read, Grep, Bash and the rest do not (a Read used to count like a Write).
    // The Codex harness reports a file change as a tool call named Write (a created file) or Edit (anything
    // else) with the changed paths, so its writes are seen the same way; its deletions are named Delete and
    // are not writes (the file is gone). Bash is never a write here: a file a shell command made is not seen.
    [[nodiscard]] bool tool_writes_file(std::string_view tool);

    // The paths a tool call names: file_path first, then the rest of `paths` (no duplicates).
    [[nodiscard]] std::vector<std::string> tool_call_paths(const ToolCallInfo& call);

    // One turn's worth of extracted (role, text) lines — role is one of
    // "user"/"assistant"/"tool_use", never the harness's own raw
    // "assistant"/"user" NDJSON type strings (those conflate the agent's
    // OWN tool_result echoes under type="user", which nothing here has a
    // use for — only kaarne_user_message is a real human turn).
    struct ParsedTurn
    {
        std::vector<std::pair<std::string, std::string>> lines;
        std::vector<ToolCallInfo> tool_calls;
        // 0 = unset (a turn with no lines is never pushed to begin with —
        // see parse_turns_from_window's own flush_turn).
        std::int64_t start_event_id = 0;
        // 0 = this turn was never closed by a real "type":"result" line
        // within the rows this call was given — a trailing, still-in-
        // flight turn, force-flushed at the end of the scan rather than
        // dropped. end_time stays empty in that same case.
        std::int64_t end_event_id = 0;
        std::string end_time;
    };

    // parse_turns_from_window's own return: `turns` unchanged in spirit,
    // plus `touched_files` — every distinct `input.file_path` string seen
    // on an Edit/Write/Read/NotebookEdit-shaped tool_use block in the
    // window, insertion order, deduped. Reuses the SAME reassembly pass
    // (one scan, not two) since orchestrator(action="changes")
    // wants "files touched per transcript tool_use" out of
    // material `transcript` already walks.
    struct ParsedWindow
    {
        std::vector<ParsedTurn> turns;
        std::vector<std::string> touched_files;
    };

    // Reassembles `rows`' raw stdout chunks into NDJSON lines (this table
    // is byte-dumb about chunk-vs-line framing — same discipline
    // ApiRoutes.cpp's own system/init scan already documents) and extracts
    // the same event shapes orchestratorTranscript.js's own
    // parseTranscriptEvents() recognizes, grouped into turns at each
    // "type":"result" boundary. A trailing partial line (the window's own
    // newest chunk, mid-write) is dropped rather than guessed at — honest,
    // not a parse error. A trailing INCOMPLETE turn (lines seen, but no
    // closing "type":"result" line yet within these rows) still counts as
    // the tail turn, with end_event_id left at 0 — see ParsedTurn's own
    // comment on why a caller that cares (TranscriptCounters.cpp) needs to
    // tell the two apart.
    [[nodiscard]] ParsedWindow parse_turns_from_window(const std::vector<Storage::TranscriptEventRow>& rows);

    // The touched-files
    // half of orchestrator(action="changes"), shared with GET /api/agent-
    // sessions/:id/changes so the two cannot drift: the newest
    // kMaxTouchedFilesRawRows persisted rows of `session_id`, parsed with
    // parse_turns_from_window, `touched_files` returned (deduped, insertion
    // order). Pure read -- never drains the live process.
    inline constexpr std::int64_t kMaxTouchedFilesRawRows = 4000;
    [[nodiscard]] std::expected<std::vector<std::string>, Error> read_session_touched_files(
        Storage::Database& db, std::string_view session_id);

    // UTF-8-safe truncation (tool_use input previews, outline turn labels —
    // both json::dump()'d into an MCP/HTTP response later, so a naive byte-
    // count cutoff mid-character throws type_error.316) is
    // kaarne::truncate_utf8_safe (TextUtils.hpp) — the ONE shared
    // implementation; this file carries no copy of its own.

    inline constexpr std::size_t kToolInputPreviewChars = 200;
} // namespace kaarne::Mcp
