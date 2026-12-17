// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/AgentSessionToolCall.hpp"

#include "kaarne/Mcp/TranscriptParsing.hpp"
#include "kaarne/Storage/ToolCallStore.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"
#include "kaarne/Storage/TranscriptStore.hpp"
#include "kaarne/TextUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace kaarne::Mcp
{
    namespace
    {
        // Test seams —
        // see this file's own AgentSessionToolCall.hpp declarations for the
        // full design. Plain atomics, same "belt-and-braces, not because
        // two different test scenarios ever race on it" posture as
        // Build::g_slow_secondary_scan_for_test/g_background_build_profile_
        // refresh_count_for_test (BuildProfileDetector.cpp).
        std::atomic<int> g_add_tool_call_fields_call_count_for_test{0};
        std::atomic<bool> g_slow_add_tool_call_fields_for_test{false};

        // See this file's own header declaration for
        // the full "why a second counter" reasoning.
        std::atomic<int> g_add_tool_call_fields_transcript_fallback_count_for_test{0};
    } // namespace

    void reset_add_tool_call_fields_call_count_for_test()
    {
        g_add_tool_call_fields_call_count_for_test.store(0, std::memory_order_relaxed);
    }

    int add_tool_call_fields_call_count_for_test()
    {
        return g_add_tool_call_fields_call_count_for_test.load(std::memory_order_relaxed);
    }

    void reset_add_tool_call_fields_transcript_fallback_count_for_test()
    {
        g_add_tool_call_fields_transcript_fallback_count_for_test.store(0, std::memory_order_relaxed);
    }

    int add_tool_call_fields_transcript_fallback_count_for_test()
    {
        return g_add_tool_call_fields_transcript_fallback_count_for_test.load(std::memory_order_relaxed);
    }

    void set_slow_add_tool_call_fields_for_test(bool slow)
    {
        g_slow_add_tool_call_fields_for_test.store(slow, std::memory_order_relaxed);
    }

    // See this file's own AgentSessionToolCall.hpp
    // declaration for the full "why this is exported, not the private
    // per-file copy it used to be" reasoning. Kept OUTSIDE the anonymous
    // namespace below (everything else in this block stays file-private)
    // specifically so ApiRoutes.cpp and ToolsOrchestrator.cpp can call it
    // by name instead of growing their own bare, zone-blind emission.
    nlohmann::json tool_call_timestamp_json(std::string stored)
    {
        if (stored.empty())
        {
            return nullptr;
        }
        if (auto space = stored.find(' '); space != std::string::npos)
        {
            stored[space] = 'T';
            stored += 'Z';
        }
        return stored;
    }

    namespace
    {
        // A worker can hang for a long time inside a
        // `git` call while fsmonitor daemons pile up, and Kaarne would show
        // nothing but "a session with no events" — lastEventAt only ever
        // moves when NEW bytes land, so a genuinely stuck tool call (no
        // new bytes at all) looks identical to healthy silence. This pairs
        // a session's newest tool_use with whatever transcript content
        // follows it (if any) to answer "is a tool call still open, and
        // for how long" WITHOUT requiring the harness to emit an explicit
        // tool_use_id-matched tool_result block: ANY later content (more
        // assistant text, another tool_use, the turn's own closing
        // "type":"result" line, or the harness's own "type":"user"
        // tool_result echo) is proof the previous call is no longer the
        // newest open thing, which is all a "stuck?" signal actually
        // needs — simpler and more robust than id-matching against a
        // block shape some harnesses might not even emit. Deliberately a
        // SEPARATE small scan, not a reuse of parse_turns_from_window
        // (TranscriptParsing.cpp): that function groups content into
        // whole TURNS at "type":"result" boundaries and tracks only tool
        // name/file_path per call — never start/end timestamps, the two
        // things this needs that it doesn't carry.
        struct LastToolCallSpan
        {
            std::string name;
            std::string input_preview;
            std::string started_at; // storage "YYYY-MM-DD HH:MM:SS" (the row.created_at this block was completed on)
            std::string ended_at;   // empty = still open as of the end of the scanned window
        };

        // The transcript-rescan fallback (sessions with no tool_call rows):
        // pairs each tool_result to its tool_use BY ID, the same rules
        // Storage::ingest_tool_call_events uses, so several calls may be open
        // at once and results may arrive in any order. A tool_use with an id
        // already open is ignored; a result naming no open call is ignored
        // (a result with no id at all falls back to the sole open call); a
        // text block / user message / "result" line / id-less tool_use /
        // result-less "user" line closes every open call. The span reported
        // is the newest-started call that is still open, else the
        // newest-started call -- what the tool_call table's own
        // in-flight-else-newest read yields.
        [[nodiscard]] std::optional<LastToolCallSpan> find_last_tool_call_span(const std::vector<Storage::TranscriptEventRow>& rows)
        {
            struct Tracked
            {
                LastToolCallSpan span;
                std::string tool_use_id; // "" = the transcript gave this tool_use no id
            };
            std::vector<Tracked> calls; // in start order

            auto is_open = [](const Tracked& call) { return call.span.ended_at.empty(); };
            auto close_all_open = [&](const std::string& at) {
                for (auto& call : calls)
                {
                    if (is_open(call))
                    {
                        call.span.ended_at = at;
                    }
                }
            };
            auto find_open = [&](const std::string& id) {
                return std::find_if(
                    calls.begin(), calls.end(), [&](const Tracked& call) { return is_open(call) && call.tool_use_id == id; });
            };

            // Every line is decoded by the
            // shared reader (Storage/TranscriptEvents), so a Codex kaarne_event
            // transcript feeds the same rules as a Claude one. Each Claude
            // rule is kept exactly, including where the old JSON walk threw
            // and abandoned the rest of a line (a wrong-typed field, a
            // malformed block): those points `return` below. A kaarne_event
            // turn_end closes every open call, whatever its outcome.
            namespace TE = Storage::TranscriptEvents;
            auto consume_line = [&](const TE::DecodedLine& decoded, const std::string& at) {
                bool user_line = false; // a Claude "user" line
                bool saw_tool_result = false;
                for (const auto& event : decoded.events)
                {
                    switch (event.kind)
                    {
                    case TE::Kind::user_message:
                    case TE::Kind::text:
                        if (event.text.wrong_type())
                        {
                            return;
                        }
                        if (!event.text.value_or("").empty())
                        {
                            close_all_open(at);
                        }
                        break;
                    case TE::Kind::tool_call:
                    {
                        if (event.id.wrong_type())
                        {
                            return;
                        }
                        const std::string tool_use_id = event.id.value_or("");
                        if (tool_use_id.empty())
                        {
                            close_all_open(at);
                        }
                        else if (find_open(tool_use_id) != calls.end())
                        {
                            break; // re-sent while still open: ignored
                        }
                        if (event.name.wrong_type())
                        {
                            return;
                        }
                        std::string preview = event.input_json.value_or("{}");
                        if (preview.size() > kToolInputPreviewChars)
                        {
                            preview = kaarne::truncate_utf8_safe(preview, kToolInputPreviewChars);
                            preview += "…";
                        }
                        calls.push_back(Tracked{
                            .span =
                                LastToolCallSpan{.name = event.name.value_or("?"), .input_preview = preview, .started_at = at, .ended_at = ""},
                            .tool_use_id = tool_use_id});
                        break;
                    }
                    case TE::Kind::user_echo:
                        // The harness's own tool_result echo
                        // (orchestratorTranscript.js's client-side parser
                        // matches it by tool_use_id): each tool_result block
                        // completes exactly the open call it names.
                        user_line = true;
                        break;
                    case TE::Kind::tool_result:
                    {
                        saw_tool_result = true;
                        if (event.id.wrong_type())
                        {
                            return;
                        }
                        const std::string result_id = event.id.value_or("");
                        auto it = calls.end();
                        if (!result_id.empty())
                        {
                            it = find_open(result_id);
                        }
                        else if (std::count_if(calls.begin(), calls.end(), is_open) == 1)
                        {
                            it = std::find_if(calls.begin(), calls.end(), is_open);
                        }
                        if (it != calls.end())
                        {
                            it->span.ended_at = at;
                        }
                        break;
                    }
                    case TE::Kind::turn_end:
                        // The turn's own closing line.
                        if (TE::turn_end_closes_turn(event))
                        {
                            close_all_open(at);
                        }
                        break;
                    case TE::Kind::malformed_block:
                        return; // the old walk threw here: the rest of the line was abandoned
                    default:
                        break; // usage, notes, errors, compaction, unrecognized
                    }
                }
                if (user_line && !saw_tool_result)
                {
                    close_all_open(at);
                }
            };

            // Same chunk-to-line reassembly as parse_turns_from_window: a
            // trailing partial line (still mid-write) is never flushed.
            TE::LineAssembler assembler;
            for (const auto& row : rows)
            {
                for (const auto& line : assembler.feed(row.body))
                {
                    consume_line(TE::decode_line(line), row.created_at);
                }
            }
            if (calls.empty())
            {
                return std::nullopt;
            }
            for (auto it = calls.rbegin(); it != calls.rend(); ++it)
            {
                if (is_open(*it))
                {
                    return it->span;
                }
            }
            return calls.back().span;
        }

        // Same julianday arithmetic RunnerStore::is_runner_stale (RunnerStore.cpp)
        // already uses for its own "how long since this stored timestamp"
        // check — that function's own header comment: SQLite already
        // parses/subtracts "YYYY-MM-DD HH:MM:SS" text columns correctly, no
        // reason for a second, C++-side timestamp parser here.
        // The arithmetic SELECT lives
        // in ToolCallStore (seconds_since_timestamp).
        [[nodiscard]] std::expected<std::int64_t, Error> seconds_since(Storage::Database& db, const std::string& timestamp)
        {
            return Storage::seconds_since_timestamp(db, timestamp);
        }

        // Converts a Storage::ToolCallStore row (the
        // indexed data) into the EXACT SAME LastToolCallSpan shape
        // find_last_tool_call_span produces from a transcript rescan, so
        // the JSON-building code below (shared by both paths) never needs
        // to know which one supplied the data. `ended_at` is simply
        // row.completed_at — empty while in flight, same "empty = still
        // open" contract LastToolCallSpan already has. Input preview
        // truncation mirrors the transcript scan's own block.at("input")
        // handling above (kToolInputPreviewChars, "…" suffix, "{}" default
        // when no parameters were recorded).
        [[nodiscard]] LastToolCallSpan to_last_tool_call_span(const Storage::ToolCallRow& row)
        {
            std::string preview = row.parameters_json.empty() ? "{}" : row.parameters_json;
            if (preview.size() > kToolInputPreviewChars)
            {
                preview = kaarne::truncate_utf8_safe(preview, kToolInputPreviewChars);
                preview += "…";
            }
            return LastToolCallSpan{
                .name = row.name,
                .input_preview = preview,
                .started_at = row.started_at,
                .ended_at = row.completed_at,
            };
        }

        // Settings default (tool has run > N min; default 15) — same "a judgment call, disclosed as
        // not yet backed by a real configurable Settings store" as
        // RunnerStore::kDefaultHeartbeatStaleSeconds; no generic app-level
        // Settings key/value store exists anywhere in this codebase yet
        // for a caller to override this from (a follow-up, not forgotten).
        constexpr std::int64_t kDefaultStuckToolMinutes = 15;

        // Combines both stuck signals into ONE field ("one field set, two consumers"): a
        // tool call open longer than kDefaultStuckToolMinutes, OR an open
        // orchestrator(wait) window past its own deadline — the SAME
        // `waiting` {since, deadline} state wait_status_json (duplicated
        // per call-site file, see its own comment) already exposes.
        // `wait`'s own poll loop is that state's FIRST consumer
        // (deciding when to give up); this is the SECOND, surfacing the
        // same state as a human-facing hint instead of a machine timeout —
        // one field set written once (AgentSessionRegistry::enter_wait/
        // exit_wait), multiple independent readers. Null when neither
        // condition holds — the common, healthy case.
        //
        // `wait_deadline_passed` used to be computed HERE via a direct
        // `registry.wait_status(session_id)` call; that registry touch is
        // exactly what let this function (called from inside a
        // write_queue job by the board-list route) deadlock against the
        // background transcript drain — see add_tool_call_fields' own
        // header comment (AgentSessionToolCall.hpp) for the full cycle.
        // The caller now resolves this on its own thread, before any
        // write_queue job starts, and passes the plain bool in.
        [[nodiscard]] nlohmann::json stuck_hint_json(
            bool wait_deadline_passed, const std::optional<LastToolCallSpan>& last_call, std::optional<std::int64_t> in_tool_for_sec)
        {
            if (last_call && last_call->ended_at.empty() && in_tool_for_sec && *in_tool_for_sec >= kDefaultStuckToolMinutes * 60)
            {
                return "tool \"" + last_call->name + "\" has been running " + std::to_string(*in_tool_for_sec / 60) + "m (> " +
                    std::to_string(kDefaultStuckToolMinutes) + "m threshold) — potentially stuck";
            }
            if (wait_deadline_passed)
            {
                return std::string("orchestrator(wait) has been polling past its own deadline — potentially stuck");
            }
            return nullptr;
        }

        // The JSON both entry points (one session, a batch) end with -- one writer, so the
        // two can never drift.
        void write_tool_call_fields(
            nlohmann::json& out, const std::optional<LastToolCallSpan>& last_call, std::optional<std::int64_t> in_tool_for_sec,
            bool wait_deadline_passed)
        {
            nlohmann::json last_tool_call_json = nullptr;
            if (last_call)
            {
                last_tool_call_json = nlohmann::json{
                    {"name", last_call->name},
                    {"inputPreview", last_call->input_preview},
                    {"startedAt", tool_call_timestamp_json(last_call->started_at)},
                    {"endedAt", tool_call_timestamp_json(last_call->ended_at)},
                };
            }
            out["lastToolCall"] = std::move(last_tool_call_json);
            out["inToolForSec"] = in_tool_for_sec ? nlohmann::json(*in_tool_for_sec) : nlohmann::json(nullptr);
            out["stuckHint"] = stuck_hint_json(wait_deadline_passed, last_call, in_tool_for_sec);
        }
    } // namespace

    std::expected<void, Error> add_tool_call_fields(
        Storage::Database& db, const std::string& session_id, std::int64_t window_rows, nlohmann::json& out,
        bool wait_deadline_passed)
    {
        g_add_tool_call_fields_call_count_for_test.fetch_add(1, std::memory_order_relaxed);

        // Tries the
        // indexed ToolCallStore read FIRST, always the first real DB op
        // this function does regardless of which path activates below.
        // See this file's own AgentSessionToolCall.hpp declaration for the
        // full fast-path/fallback design.
        auto in_flight = Storage::tool_call_in_flight(db, session_id);
        if (!in_flight)
        {
            return std::unexpected(in_flight.error());
        }

        // Test seam — see
        // set_slow_add_tool_call_fields_for_test's own header comment; off
        // by default, zero cost in production.
        if (g_slow_add_tool_call_fields_for_test.load(std::memory_order_relaxed))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        std::optional<LastToolCallSpan> last_call;
        if (in_flight->state == Storage::ToolCallSessionState::no_rows)
        {
            // A session with no rows in the derived index yet (pre-migration) — nothing to
            // read; the ONLY case that still falls through to today's
            // transcript-window rescan.
            g_add_tool_call_fields_transcript_fallback_count_for_test.fetch_add(1, std::memory_order_relaxed);
            auto window = Storage::read_transcript_events_window(db, session_id, 0, window_rows);
            if (!window)
            {
                return std::unexpected(window.error());
            }
            last_call = find_last_tool_call_span(window->rows);
        }
        else if (in_flight->state == Storage::ToolCallSessionState::in_flight)
        {
            last_call = to_last_tool_call_span(*in_flight->row);
        }
        else
        {
            // idle: rows exist, none currently open — the newest row IS
            // the last call, already closed. tool_call_in_flight's own
            // `row` is unset for this state (see its header comment), so
            // fetch it directly via the timeline read instead.
            auto newest = Storage::tool_call_timeline(db, session_id, 1);
            if (!newest)
            {
                return std::unexpected(newest.error());
            }
            if (!newest->empty())
            {
                last_call = to_last_tool_call_span(newest->front());
            }
        }

        std::optional<std::int64_t> in_tool_for_sec;
        if (last_call && last_call->ended_at.empty())
        {
            auto elapsed = seconds_since(db, last_call->started_at);
            if (!elapsed)
            {
                return std::unexpected(elapsed.error());
            }
            in_tool_for_sec = *elapsed;
        }
        write_tool_call_fields(out, last_call, in_tool_for_sec, wait_deadline_passed);
        return {};
    }

    std::expected<void, Error> add_tool_call_fields_batch(
        Storage::Database& db, const std::vector<ToolCallFieldsTarget>& targets, std::int64_t window_rows)
    {
        if (targets.empty())
        {
            return {};
        }
        std::vector<std::string> ids;
        ids.reserve(targets.size());
        for (const auto& target : targets)
        {
            ids.push_back(target.session_id);
        }

        // Statements 1+2 (per chunk of ids): the newest open row and the newest row of every session.
        auto calls = Storage::tool_call_last_calls_for_sessions(db, ids);
        if (!calls)
        {
            return std::unexpected(calls.error());
        }

        // Statement 3: the transcript windows of the sessions with no tool_call row at all (the
        // pre-migration fallback); none in a migrated instance.
        std::vector<std::string> fallback_ids;
        for (const auto& id : ids)
        {
            if (!calls->at(id).newest)
            {
                fallback_ids.push_back(id);
            }
        }
        std::unordered_map<std::string, std::vector<Storage::TranscriptEventRow>> tails;
        if (!fallback_ids.empty())
        {
            auto read = Storage::read_transcript_event_tails(db, fallback_ids, window_rows);
            if (!read)
            {
                return std::unexpected(read.error());
            }
            tails = std::move(*read);
        }

        struct Resolved
        {
            std::optional<LastToolCallSpan> last_call;
            std::optional<std::int64_t> in_tool_for_sec;
            bool needs_elapsed = false; // a still-open span of the transcript fallback
        };
        std::vector<Resolved> resolved(targets.size());
        std::vector<std::string> elapsed_timestamps;
        std::vector<std::size_t> elapsed_owner;
        for (std::size_t i = 0; i < targets.size(); ++i)
        {
            g_add_tool_call_fields_call_count_for_test.fetch_add(1, std::memory_order_relaxed);
            if (g_slow_add_tool_call_fields_for_test.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            const auto& found = calls->at(targets[i].session_id);
            auto& item = resolved[i];
            if (!found.newest)
            {
                g_add_tool_call_fields_transcript_fallback_count_for_test.fetch_add(1, std::memory_order_relaxed);
                item.last_call = find_last_tool_call_span(tails[targets[i].session_id]);
                if (item.last_call && item.last_call->ended_at.empty())
                {
                    elapsed_timestamps.push_back(item.last_call->started_at);
                    elapsed_owner.push_back(i);
                }
            }
            else if (found.open)
            {
                item.last_call = to_last_tool_call_span(*found.open);
                item.in_tool_for_sec = found.open_elapsed_sec;
            }
            else
            {
                item.last_call = to_last_tool_call_span(*found.newest);
            }
        }

        // Statement 4 (only when a fallback span is still open): their elapsed seconds.
        if (!elapsed_timestamps.empty())
        {
            auto elapsed = Storage::seconds_since_timestamps(db, elapsed_timestamps);
            if (!elapsed)
            {
                return std::unexpected(elapsed.error());
            }
            for (std::size_t k = 0; k < elapsed_owner.size(); ++k)
            {
                resolved[elapsed_owner[k]].in_tool_for_sec = (*elapsed)[k];
            }
        }

        for (std::size_t i = 0; i < targets.size(); ++i)
        {
            write_tool_call_fields(*targets[i].out, resolved[i].last_call, resolved[i].in_tool_for_sec, targets[i].wait_deadline_passed);
        }
        return {};
    }
} // namespace kaarne::Mcp
