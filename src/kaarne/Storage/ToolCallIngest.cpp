// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ToolCallIngest.hpp"

#include "kaarne/Storage/ToolCallStore.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        namespace TE = TranscriptEvents;

        // Per-session_id incremental state — see ToolCallIngest.hpp's own
        // header comment for the full design. `buf` is the reassembly half;
        // `open_calls` is every tool_call row this session currently has
        // open (parallel tool_use blocks leave SEVERAL open at once), each
        // keyed by the transcript's own tool_use "id" so a tool_result is
        // paired by id, never by position.
        struct OpenCall
        {
            std::int64_t call_id = 0;
            std::string tool_use_id; // "" = the transcript gave this tool_use no id (cannot be matched by id)
        };

        struct SessionIngestState
        {
            std::string buf;                  // trailing bytes not yet resolved into a complete line
            std::vector<OpenCall> open_calls; // open rows, in start order
        };

        // Guards g_ingest_state ONLY — see ToolCallIngest.hpp's header
        // comment on why production never actually contends on this (one
        // writer jthread) and why the mutex exists anyway (direct unit
        // test calls). Held across this module's own DB calls too
        // (tool_call_start/tool_call_complete): unlike ToolsOrchestrator.
        // cpp's pending_unpersisted_output (which specifically must
        // release its lock before a SLOW, possibly-retried async write so
        // other sessions' drain ticks aren't blocked), every DB call this
        // module makes happens SYNCHRONOUSLY, on the same single writer
        // thread that would be the only other possible contender anyway —
        // there is no concurrent tick to unblock.
        std::mutex g_ingest_mutex;
        std::unordered_map<std::string, SessionIngestState> g_ingest_state;

        // Completes one open call (server-computed completed_at/
        // duration_ms, per ToolCallStore::tool_call_complete's own
        // contract). Best effort: a failure (e.g. the row was already
        // completed by some earlier, now-stale bookkeeping) is swallowed,
        // never propagated — see ToolCallIngest.hpp's header comment.
        void complete_call(
            Database& db, const OpenCall& call, std::optional<std::string_view> result_json, std::optional<std::string_view> error)
        {
            (void)tool_call_complete(db, call.call_id, result_json, error);
        }

        // Closes EVERY open call with no completion payload — the "something
        // undeniably started after these" signals (a text block, the user's
        // own message, the turn's "result" line, an id-less tool_use). An
        // honest "it ended, no captured result" completion, not a
        // fabricated success.
        void close_all_open_calls(Database& db, SessionIngestState& state)
        {
            for (const auto& call : state.open_calls)
            {
                complete_call(db, call, std::string_view(""), std::nullopt);
            }
            state.open_calls.clear();
        }

        // Completes exactly the open call a tool_result names. An unmatched
        // result touches nothing — it is NEVER attached to some other call.
        // A result with no tool_use_id at all (a harness that doesn't echo
        // ids) falls back to the sole open call, and only when exactly one
        // is open and so unambiguous.
        //
        // Fed a decoded event (Storage/
        // TranscriptEvents) instead of the raw block. Returns false where the
        // pre-module block walk threw — a wrong-typed tool_use_id, or a
        // wrong-typed is_error on a MATCHED result — and the rest of the line
        // was abandoned; the caller stops the line there, as before.
        [[nodiscard]] bool complete_from_result(Database& db, SessionIngestState& state, const TE::Event& result)
        {
            if (result.id.wrong_type())
            {
                return false;
            }
            const std::string result_id = result.id.value_or("");
            auto it = state.open_calls.end();
            if (!result_id.empty())
            {
                it = std::find_if(state.open_calls.begin(), state.open_calls.end(),
                    [&](const OpenCall& call) { return call.tool_use_id == result_id; });
            }
            else if (state.open_calls.size() == 1)
            {
                it = state.open_calls.begin();
            }
            if (it == state.open_calls.end())
            {
                return true;
            }

            if (result.is_error_state == TE::FieldState::wrong_type)
            {
                return false;
            }
            const bool is_error = result.is_error;
            const std::string content_json = result.content_json.value_or("");
            // Explicit std::string_view(...) wrap, not a bare
            // std::string -- std::optional<std::string_view>'s own
            // converting constructor won't chain through string's OWN
            // implicit conversion to string_view (two user-defined
            // conversions in one implicit sequence, not legal C++).
            if (is_error)
            {
                complete_call(db, *it, std::nullopt, std::string_view(content_json));
            }
            else
            {
                complete_call(db, *it, std::string_view(content_json), std::nullopt);
            }
            state.open_calls.erase(it);
            return true;
        }

        // One tool call starting. Returns false where the pre-module walk
        // threw (a wrong-typed id or name) and abandoned the rest of the line.
        [[nodiscard]] bool start_call(Database& db, const std::string& session_id, SessionIngestState& state, const TE::Event& call)
        {
            if (call.id.wrong_type())
            {
                return false;
            }
            const std::string tool_use_id = call.id.value_or("");
            if (tool_use_id.empty())
            {
                // Nothing to pair a result against later: fall
                // back to the "another tool_use closes the open
                // one" rule. A tool_use WITH an id is a
                // parallel call and leaves the others open --
                // each is closed by its own tool_result.
                close_all_open_calls(db, state);
            }
            else if (std::any_of(state.open_calls.begin(), state.open_calls.end(),
                         [&](const OpenCall& open) { return open.tool_use_id == tool_use_id; }))
            {
                // The same tool_use re-sent while still open
                // (a replayed / duplicated line): idempotent per
                // (session, tool_use_id) -- no new row, the open
                // call is left exactly as it was.
                return true;
            }

            if (call.name.wrong_type())
            {
                return false;
            }
            const std::string name = call.name.value_or("?");
            const std::string params = call.input_json.value_or("");
            auto started = tool_call_start(db, session_id, name, params, tool_use_id);
            if (started)
            {
                state.open_calls.push_back(OpenCall{.call_id = *started, .tool_use_id = tool_use_id});
                if (state.open_calls.size() > kMaxOpenToolCallsPerSession)
                {
                    // A session that never answers its calls must
                    // not grow this list without bound: retire the
                    // OLDEST open call, honestly completed with no
                    // captured result (a late result naming it is
                    // then an ordinary unmatched result).
                    complete_call(db, state.open_calls.front(), std::string_view(""), std::nullopt);
                    state.open_calls.erase(state.open_calls.begin());
                }
            }
            // A failed tool_call_start is swallowed -- best
            // effort, see this file's own header comment.
            return true;
        }

        // Processes exactly one complete NDJSON line already pulled out of
        // the session's buffer — mirrors find_last_tool_call_span's own
        // per-line switch (AgentSessionToolCall.cpp:130-187) but single-
        // slot-stateful instead of full-window-rescan, and extracts real
        // result/error data from a matched tool_result instead of only
        // recording that SOMETHING closed the span.
        //
        // The line is decoded by the shared reader
        // (Storage/TranscriptEvents), which never throws. Every place the
        // pre-module walk threw out of a line (a malformed block, a wrong-
        // typed field) is an explicit `return` below, at the same point, so
        // the work done before it stays done and nothing after it runs —
        // exactly the old try/catch's "skip, don't guess".
        void process_line(Database& db, const std::string& session_id, SessionIngestState& state, const std::string& line)
        {
            const auto decoded = TE::decode_line(line);
            bool user_line = false;       // a Claude "user" line with a content array is open
            bool saw_tool_result = false; // ... and carried at least one tool_result
            for (const auto& event : decoded.events)
            {
                switch (event.kind)
                {
                case TE::Kind::user_message:
                    // "something undeniably started after these": the user's own message.
                    if (event.text.wrong_type())
                    {
                        return;
                    }
                    if (event.text.ok() && !event.text.value.empty())
                    {
                        close_all_open_calls(db, state);
                    }
                    break;
                case TE::Kind::text:
                    if (event.text.wrong_type())
                    {
                        return;
                    }
                    if (event.text.ok() && !event.text.value.empty())
                    {
                        close_all_open_calls(db, state);
                    }
                    break;
                case TE::Kind::tool_call:
                    if (!start_call(db, session_id, state, event))
                    {
                        return;
                    }
                    break;
                case TE::Kind::malformed_block:
                    return;
                case TE::Kind::user_echo:
                    if (!event.has_content_array)
                    {
                        // A user line carrying no content array: same
                        // "something happened after" close as below.
                        close_all_open_calls(db, state);
                        return;
                    }
                    user_line = true;
                    break;
                case TE::Kind::tool_result:
                    saw_tool_result = true;
                    if (!complete_from_result(db, state, event))
                    {
                        return;
                    }
                    break;
                case TE::Kind::turn_end:
                    // A Claude "result" always closes; a harness-neutral event line's turn_end
                    // closes when it ends the turn (TranscriptEvents).
                    if (TE::turn_end_closes_turn(event))
                    {
                        close_all_open_calls(db, state);
                    }
                    break;
                default:
                    break; // usage, notes, errors, compaction, unrecognized
                }
            }
            if (user_line && !saw_tool_result)
            {
                // A user line carrying no tool_result at all: same
                // "something happened after" close as before.
                close_all_open_calls(db, state);
            }
        }
    } // namespace

    void ingest_tool_call_events(Database& db, std::string_view session_id, std::string_view body)
    {
        if (session_id.empty() || body.empty())
        {
            // append_transcript_event already refuses these before this is
            // ever reached -- belt-and-braces against a direct unit-test
            // call, same discipline this file's precedent elsewhere uses.
            return;
        }

        const std::string session_id_str(session_id);

        std::lock_guard<std::mutex> lock(g_ingest_mutex);
        SessionIngestState& state = g_ingest_state[session_id_str];

        state.buf.append(body);
        std::size_t pos = 0;
        while (true)
        {
            const auto newline = state.buf.find('\n', pos);
            if (newline == std::string::npos)
            {
                break;
            }
            const std::string line = state.buf.substr(pos, newline - pos);
            pos = newline + 1;
            if (!line.empty())
            {
                process_line(db, session_id_str, state, line);
            }
        }
        // Drop everything already consumed; the trailing partial line (if
        // any) carries into the next call for this session_id.
        state.buf.erase(0, pos);
    }
} // namespace kaarne::Storage
