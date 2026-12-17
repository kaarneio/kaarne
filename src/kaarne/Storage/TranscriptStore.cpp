// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/TranscriptStore.hpp"

#include "kaarne/Storage/SqlTokens.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/ToolCallIngest.hpp"
#include "kaarne/Storage/TranscriptEvents.hpp"
#include "kaarne/Storage/UsageIngest.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // The test-only fault seam (TranscriptStore.hpp). The
        // atomic flag keeps the production cost at one relaxed load; the hook
        // itself is copied out under the mutex and called outside it.
        std::atomic<bool> g_append_fault_hook_set{false};
        std::mutex g_append_fault_hook_mutex;
        TranscriptAppendFaultHook g_append_fault_hook;

        [[nodiscard]] std::optional<Error> run_append_fault_hook(
            Database& db, std::string_view session_id, TranscriptAppendFaultPoint point)
        {
            if (!g_append_fault_hook_set.load(std::memory_order_relaxed))
            {
                return std::nullopt;
            }
            TranscriptAppendFaultHook hook;
            {
                std::lock_guard<std::mutex> lock(g_append_fault_hook_mutex);
                hook = g_append_fault_hook;
            }
            return hook ? hook(db, session_id, point) : std::nullopt;
        }
    } // namespace

    void set_transcript_append_fault_hook_for_testing(TranscriptAppendFaultHook hook)
    {
        std::lock_guard<std::mutex> lock(g_append_fault_hook_mutex);
        g_append_fault_hook_set.store(static_cast<bool>(hook), std::memory_order_relaxed);
        g_append_fault_hook = std::move(hook);
    }

    std::expected<std::int64_t, Error> append_transcript_event(
        Database& db, std::string_view session_id, std::string_view body)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "append_transcript_event: session_id must not be empty"});
        }
        if (body.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "append_transcript_event: body must not be empty"});
        }
        if (auto injected = run_append_fault_hook(db, session_id, TranscriptAppendFaultPoint::BeforeInsert))
        {
            return std::unexpected(std::move(*injected));
        }
        // Whether the caller has a transaction open around this
        // append (the drain batch, a host-backed chunk with its cursor). Read
        // before any write here, checked again after the derived writes below.
        const bool in_caller_transaction = db.in_transaction();

        // The append path's one token ({NOW}) is expanded once
        // per dialect, at first use, instead of on every call. The expanded
        // text holds no '{', so Statement::create hands it to the driver as
        // is; it is the same text the prepare-time expander would produce.
        static constexpr std::string_view kAppendSql =
            "INSERT INTO agent_transcript_event (session_id, body, created_at) VALUES (?, ?, {NOW}) RETURNING event_id";
        static const std::string kAppendSqlite = expand_sql_tokens(Dialect::Sqlite, kAppendSql);
        static const std::string kAppendPostgres = expand_sql_tokens(Dialect::Postgres, kAppendSql);
        auto insert = Statement::create(db, db.dialect() == Dialect::Postgres ? kAppendPostgres : kAppendSqlite);
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind_blob(2, body); !r)
        {
            return std::unexpected(r.error());
        }
        // INSERT ... RETURNING event_id: the id the engine assigns (this table
        // is the one exception that lets it assign the id -- see this file's
        // own header comment on why event_id must be a real rowid, not a
        // pre-generated random one) comes back from the INSERT itself, so no
        // second SQLite-only statement (SELECT last_insert_rowid()) is needed.
        auto inserted = insert->step();
        if (!inserted)
        {
            return std::unexpected(inserted.error());
        }
        if (!*inserted)
        {
            return std::unexpected(Error{.code = 0, .message = "append_transcript_event: INSERT ... RETURNING produced no row"});
        }
        const auto event_id = insert->column_int64(0);
        // Drain to DONE: the autocommit INSERT commits (and any commit
        // error surfaces through step(), failing the append as the old
        // exec path did) HERE, before the derived-index writes below --
        // never at Statement destruction after them.
        for (;;)
        {
            auto more = insert->step();
            if (!more)
            {
                return std::unexpected(more.error());
            }
            if (!*more)
            {
                break;
            }
        }

        // The ONE hook point both transports reach, see ToolCallIngest
        // .hpp's own header comment for the full design. Runs AFTER the
        // raw chunk is already durably committed to agent_transcript_event
        // (the source of truth) — a tool_call ingest failure never fails
        // this append, it's a best-effort derived index.
        ingest_tool_call_events(db, session_id, body);
        // Same hook, same bytes: per-session model
        // usage (UsageIngest.hpp), coalesced to one agent_session UPDATE per
        // turn end / 10 s / terminal status, never one per event.
        ingest_usage_events(db, session_id, body);
        (void)run_append_fault_hook(db, session_id, TranscriptAppendFaultPoint::AfterInsert); // ignored, as the ingest failures are

        // The two ingest calls above swallow their own failures. When one of
        // their statements fails with IOERR/FULL/NOMEM inside the caller's
        // transaction ("cannot commit - no transaction is active"), SQLite rolls that whole transaction back by itself --
        // this row included -- and the caller, seeing success, used to go on:
        // its next statements ran in autocommit (committing on their own) and
        // its COMMIT failed with rc 1. Report the rollback here instead, so
        // the caller stops with nothing of its transaction committed and can
        // re-run the whole of it.
        if (in_caller_transaction && !db.in_transaction())
        {
            return std::unexpected(Error{.code = kErrorTransactionRolledBack,
                .message = "append_transcript_event: the enclosing transaction was rolled back by SQLite after a failed "
                           "derived-index write (IOERR/FULL/NOMEM); nothing in it was committed"});
        }

        return event_id;
    }

    std::expected<std::vector<TranscriptEventRow>, Error> read_transcript_events(
        Database& db, std::string_view session_id, std::int64_t since_event_id)
    {
        auto select = Statement::create(
            db,
            "SELECT event_id, body, created_at FROM agent_transcript_event "
            "WHERE session_id = ? AND event_id > ? ORDER BY event_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, since_event_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<TranscriptEventRow> out;
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            TranscriptEventRow event;
            event.event_id = select->column_int64(0);
            event.session_id = std::string(session_id);
            event.body = select->column_blob(1);
            event.created_at = select->column_text(2);
            out.push_back(std::move(event));
        }
        return out;
    }

    std::expected<TranscriptWindow, Error> read_transcript_events_window(
        Database& db, std::string_view session_id, std::int64_t before_event_id, std::int64_t limit)
    {
        if (limit <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "read_transcript_events_window: limit must be positive"});
        }

        // Two statement shapes rather than one "(?2 <= 0 OR event_id < ?2)"
        // catch-all: the OR form degrades a deep backfill (small cursor in a
        // long session) into a backward scan over every NEWER row just to
        // filter each one out, where the bounded form seeks the
        // (session_id, event_id) index straight to the cursor and walks
        // only the `limit + 1` rows it actually returns.
        const bool bounded = before_event_id > 0;
        auto select = Statement::create(
            db,
            bounded
                ? "SELECT event_id, body, created_at FROM agent_transcript_event "
                  "WHERE session_id = ? AND event_id < ? ORDER BY event_id DESC LIMIT ?"
                : "SELECT event_id, body, created_at FROM agent_transcript_event "
                  "WHERE session_id = ? ORDER BY event_id DESC LIMIT ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (bounded)
        {
            if (auto r = select->bind(2, before_event_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // limit + 1: the one extra row is purely a has_more probe — if it
        // materializes, an older row exists beyond the window and the row
        // itself is dropped, never returned.
        if (auto r = select->bind(bounded ? 3 : 2, limit + 1); !r)
        {
            return std::unexpected(r.error());
        }

        // Collected newest-first (the DESC walk's own order), flipped to
        // ascending below so callers get read_transcript_events' ordering.
        TranscriptWindow window;
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            if (std::cmp_equal(window.rows.size(), limit))
            {
                window.has_more = true;
                break;
            }
            TranscriptEventRow event;
            event.event_id = select->column_int64(0);
            event.session_id = std::string(session_id);
            event.body = select->column_blob(1);
            event.created_at = select->column_text(2);
            window.rows.push_back(std::move(event));
        }
        std::ranges::reverse(window.rows);
        return window;
    }

    std::expected<std::unordered_map<std::string, std::vector<TranscriptEventRow>>, Error> read_transcript_event_tails(
        Database& db, const std::vector<std::string>& session_ids, std::int64_t limit)
    {
        if (limit <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "read_transcript_event_tails: limit must be positive"});
        }
        constexpr std::size_t kChunk = 400;
        std::unordered_map<std::string, std::vector<TranscriptEventRow>> out;
        for (const auto& id : session_ids)
        {
            out.try_emplace(id);
        }
        for (std::size_t first = 0; first < session_ids.size(); first += kChunk)
        {
            const std::size_t last = std::min(session_ids.size(), first + kChunk);

            // Statement 1: each session's cutoff = the event_id of its `limit`-th newest row
            // (NULL = it has fewer rows than that, so every row is in the window).
            std::string cutoff_sql = "WITH w(sid) AS (VALUES ";
            for (std::size_t i = first; i < last; ++i)
            {
                cutoff_sql += i == first ? "(?)" : ",(?)";
            }
            cutoff_sql += ") SELECT sid, (SELECT e.event_id FROM agent_transcript_event e WHERE e.session_id = w.sid "
                          "ORDER BY e.event_id DESC LIMIT 1 OFFSET ?) FROM w";
            auto cutoffs = Statement::create(db, cutoff_sql);
            if (!cutoffs)
            {
                return std::unexpected(cutoffs.error());
            }
            int param = 1;
            for (std::size_t i = first; i < last; ++i)
            {
                if (auto r = cutoffs->bind(param++, std::string_view(session_ids[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = cutoffs->bind(param, limit - 1); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::pair<std::string, std::int64_t>> lows;
            while (true)
            {
                auto row = cutoffs->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                lows.emplace_back(cutoffs->column_text(0), cutoffs->column_is_null(1) ? 0 : cutoffs->column_int64(1));
            }
            if (lows.empty())
            {
                continue;
            }

            // Statement 2: the rows at or above each cutoff (index seek per session on
            // (session_id, event_id)); event_id is global, so one ORDER BY orders every session.
            std::string rows_sql = "WITH w(sid, lo) AS (VALUES ";
            for (std::size_t i = 0; i < lows.size(); ++i)
            {
                rows_sql += i == 0 ? "(?,?)" : ",(?,?)";
            }
            rows_sql += ") SELECT e.session_id, e.event_id, e.body, e.created_at FROM w "
                        "JOIN agent_transcript_event e ON e.session_id = w.sid AND e.event_id >= w.lo ORDER BY e.event_id";
            auto select = Statement::create(db, rows_sql);
            if (!select)
            {
                return std::unexpected(select.error());
            }
            param = 1;
            for (const auto& [sid, lo] : lows)
            {
                if (auto r = select->bind(param++, std::string_view(sid)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = select->bind(param++, lo); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            while (true)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                TranscriptEventRow event;
                event.session_id = select->column_text(0);
                event.event_id = select->column_int64(1);
                event.body = select->column_blob(2);
                event.created_at = select->column_text(3);
                out[event.session_id].push_back(std::move(event));
            }
        }
        return out;
    }

    std::expected<bool, Error> transcript_events_exist(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db, "SELECT 1 FROM agent_transcript_event WHERE session_id = ? LIMIT 1");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row;
    }

    std::expected<std::int64_t, Error> latest_transcript_event_id(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(db, "SELECT COALESCE(MAX(event_id), 0) FROM agent_transcript_event WHERE session_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? select->column_int64(0) : std::int64_t{0};
    }

    std::expected<bool, Error> transcript_turn_started_after(Database& db, std::string_view session_id, std::int64_t after_event_id)
    {
        auto rows = read_transcript_events(db, session_id, after_event_id);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        TranscriptEvents::LineAssembler assembler;
        for (const auto& row : *rows)
        {
            for (const auto& line : assembler.feed(row.body))
            {
                if (TranscriptEvents::line_is_turn_outcome(line))
                {
                    return true;
                }
                const auto decoded = TranscriptEvents::decode_line(line);
                if (decoded.claude_type == "assistant")
                {
                    return true;
                }
                for (const auto& event : decoded.events)
                {
                    if (event.from_kaarne_event &&
                        (event.kind == TranscriptEvents::Kind::tool_call || (event.kind == TranscriptEvents::Kind::text && event.role == "assistant")))
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    std::expected<std::optional<TranscriptEventRow>, Error> find_last_compaction_note(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT event_id, body, created_at FROM agent_transcript_event "
            "WHERE session_id = ? AND length(body) <= 4096 "
            "AND {POSITION(body, CAST('\"kaarne_context_note\"' AS BLOB))} > 0 "
            "AND {POSITION(body, CAST('\"phase\":\"compact_' AS BLOB))} > 0 "
            "ORDER BY event_id DESC LIMIT 1");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<TranscriptEventRow>{};
        }
        TranscriptEventRow event;
        event.event_id = select->column_int64(0);
        event.session_id = std::string(session_id);
        event.body = select->column_blob(1);
        event.created_at = select->column_text(2);
        return std::optional<TranscriptEventRow>(std::move(event));
    }

    namespace
    {
        // The last line of `chunk` (whole NDJSON lines; a trailing segment
        // without a newline counts too) that `pick` accepts, or empty.
        template <typename Pick>
        [[nodiscard]] std::string_view last_line_where(std::string_view chunk, Pick pick)
        {
            std::string_view found;
            while (!chunk.empty())
            {
                const auto newline = chunk.find('\n');
                const auto line = chunk.substr(0, newline);
                if (pick(line))
                {
                    found = line;
                }
                if (newline == std::string_view::npos)
                {
                    break;
                }
                chunk.remove_prefix(newline + 1);
            }
            return found;
        }
    } // namespace

    std::expected<std::optional<std::string>, Error> find_last_turn_end_at(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT body, created_at FROM ("
            "SELECT event_id, body, created_at FROM agent_transcript_event WHERE session_id = ?1 "
            "ORDER BY event_id DESC LIMIT ?2) "
            "WHERE {POSITION(body, CAST('\"type\":\"result\"' AS BLOB))} > 0 "
            "OR {POSITION(body, CAST('\"kaarne_event\"' AS BLOB))} > 0 "
            "ORDER BY event_id DESC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, kLastTurnRecentChunks); !r)
        {
            return std::unexpected(r.error());
        }
        const auto is_success = [](std::string_view line) {
            if (!TranscriptEvents::line_is_turn_outcome(line))
            {
                return false;
            }
            const auto outcome = TranscriptEvents::turn_outcome_of(line);
            return outcome.has_value() && outcome->outcome == "success";
        };
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{};
            }
            const auto chunk = select->column_blob(0);
            if (!last_line_where(chunk, is_success).empty())
            {
                return std::optional<std::string>(select->column_text(1));
            }
        }
    }

    // Which line is an error and which line clears it
    // are Storage/TranscriptEvents' line_is_harness_error /
    // line_clears_harness_error. Only a kaarne_event v1 line
    // is an error line (decoded). The SQL prefilter admits kaarne_event
    // chunks, and the chunk scan walks newest first until one holds an
    // error line.
    std::expected<std::optional<TranscriptEventRow>, Error> find_last_harness_error(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT event_id, body, created_at FROM ("
            "SELECT event_id, body, created_at FROM agent_transcript_event WHERE session_id = ?1 "
            "ORDER BY event_id DESC LIMIT ?2) "
            "WHERE length(body) <= ?3 AND {POSITION(body, CAST('\"kaarne_event\"' AS BLOB))} > 0 "
            "ORDER BY event_id DESC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, kHarnessErrorRecentChunks); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(3, kHarnessErrorMaxChunkBytes); !r)
        {
            return std::unexpected(r.error());
        }
        TranscriptEventRow event;
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<TranscriptEventRow>{};
            }
            const auto chunk = select->column_blob(1);
            // Keep just the error line (the last one if a chunk holds several).
            const auto found = last_line_where(chunk, TranscriptEvents::line_is_harness_error);
            if (found.empty())
            {
                continue;
            }
            event.event_id = select->column_int64(0);
            event.session_id = std::string(session_id);
            event.body = std::string(found);
            event.created_at = select->column_text(2);
            break;
        }

        // A turn-completing line in a LATER chunk means a later turn completed.
        auto later = Statement::create(
            db,
            "SELECT body FROM agent_transcript_event WHERE session_id = ?1 AND event_id > ?2 "
            "AND ({POSITION(body, CAST('\"type\":\"result\"' AS BLOB))} > 0 OR {POSITION(body, CAST('\"kaarne_event\"' AS BLOB))} > 0) "
            "ORDER BY event_id");
        if (!later)
        {
            return std::unexpected(later.error());
        }
        if (auto r = later->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = later->bind(2, event.event_id); !r)
        {
            return std::unexpected(r.error());
        }
        while (true)
        {
            auto cleared = later->step();
            if (!cleared)
            {
                return std::unexpected(cleared.error());
            }
            if (!*cleared)
            {
                break;
            }
            if (!last_line_where(later->column_blob(0), TranscriptEvents::line_clears_harness_error).empty())
            {
                return std::optional<TranscriptEventRow>{};
            }
        }
        return std::optional<TranscriptEventRow>(std::move(event));
    }

    namespace
    {
        // The chunk walks of find_last_codex_turn_outcome and
        // find_last_claude_api_error, fed one prefiltered chunk at a time newest first, so the per-row reads and the
        // board poll's batched read (find_claude_turn_facts_for_sessions) decide with the same code. `done` = the
        // answer is known; feeding stops there (the per-row reads used to return at that point).

        // The newest outcome line of the newest chunk that has one (whole NDJSON lines).
        struct TurnOutcomeScan
        {
            std::optional<TranscriptEventRow> found;
            bool done = false;

            void feed(std::string_view chunk, std::int64_t event_id, std::string_view session_id, std::string created_at)
            {
                std::string_view view(chunk);
                std::string_view line_found;
                while (!view.empty())
                {
                    const auto newline = view.find('\n');
                    const auto line = view.substr(0, newline);
                    if (TranscriptEvents::line_is_turn_outcome(line))
                    {
                        line_found = line;
                    }
                    if (newline == std::string_view::npos)
                    {
                        break;
                    }
                    view.remove_prefix(newline + 1);
                }
                if (line_found.empty())
                {
                    return;
                }
                TranscriptEventRow event;
                event.event_id = event_id;
                event.session_id = std::string(session_id);
                event.body = std::string(line_found);
                event.created_at = std::move(created_at);
                found = std::move(event);
                done = true;
            }
        };

        // Each chunk's lines newest first: the first `result` line decides (an API error, or a normal turn that
        // clears it); the first system/api_retry line after it in that walk belongs to the same turn, and the next
        // older `result` line ends the turn's window.
        struct ClaudeApiErrorScan
        {
            std::optional<ClaudeApiErrorFacts> found;
            std::optional<ClaudeLiveRetry> live_retry; // An api_retry newer than every result line
            bool seen_result = false;
            bool have_retry = false;
            bool done = false;

            void feed(std::string_view chunk, const std::string& created_at)
            {
                std::vector<std::string_view> lines;
                for (std::string_view rest(chunk); !rest.empty();)
                {
                    const auto newline = rest.find('\n');
                    lines.push_back(rest.substr(0, newline));
                    if (newline == std::string_view::npos)
                    {
                        break;
                    }
                    rest.remove_prefix(newline + 1);
                }
                for (auto it = lines.rbegin(); it != lines.rend(); ++it)
                {
                    const auto line = *it;
                    if (line.find(TranscriptEvents::kClaudeResultTypeMarker) != std::string_view::npos)
                    {
                        if (found)
                        {
                            done = true; // the previous turn's result: this turn's window is closed
                            return;
                        }
                        const auto error = TranscriptEvents::api_error_of(line);
                        if (!error)
                        {
                            // The newest turn ended normally (or with a non-API failure): nothing to show. A non-result
                            // line that merely quotes the marker is not api_error_of's type "result" and is skipped.
                            if (TranscriptEvents::turn_outcome_of(line))
                            {
                                seen_result = true;
                                if (TranscriptEvents::line_clears_harness_error(line))
                                {
                                    done = true;
                                    return;
                                }
                            }
                            continue;
                        }
                        seen_result = true;
                        found = ClaudeApiErrorFacts{.error = *error, .retries_attempt = 0, .retries_max = 0, .created_at = created_at};
                    }
                    else if (!seen_result && !found && !live_retry && line.find("\"api_retry\"") != std::string_view::npos)
                    {
                        // No result line seen yet in this newest-first walk, so the turn is still running.
                        if (const auto retry = TranscriptEvents::api_retry_of(line))
                        {
                            live_retry = ClaudeLiveRetry{.attempt = retry->attempt, .max = retry->max_retries};
                        }
                    }
                    else if (found && !have_retry && line.find("\"api_retry\"") != std::string_view::npos)
                    {
                        if (const auto retry = TranscriptEvents::api_retry_of(line))
                        {
                            found->retries_attempt = retry->attempt;
                            found->retries_max = retry->max_retries;
                            have_retry = true;
                        }
                    }
                }
            }
        };
    } // namespace

    // The newest Codex turn-outcome line.
    // The line rule is the shared reader's
    // TranscriptEvents::line_is_turn_outcome (the Claude-shape rule is kept
    // exactly; a kaarne_event turn_end, or a process_exited/transport_failed
    // error naming a turn, is an outcome too), and the SQL prefilter also
    // admits kaarne_event chunks.
    std::expected<std::optional<TranscriptEventRow>, Error> find_last_codex_turn_outcome(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT event_id, body, created_at FROM ("
            "SELECT event_id, body, created_at FROM agent_transcript_event WHERE session_id = ?1 "
            "ORDER BY event_id DESC LIMIT ?2) "
            "WHERE length(body) <= ?3 AND ({POSITION(body, CAST('\"type\":\"result\"' AS BLOB))} > 0 "
            "OR {POSITION(body, CAST('\"kaarne_event\"' AS BLOB))} > 0) "
            "ORDER BY event_id DESC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, kHarnessErrorRecentChunks); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(3, kHarnessErrorMaxChunkBytes); !r)
        {
            return std::unexpected(r.error());
        }
        TurnOutcomeScan scan;
        while (!scan.done)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            scan.feed(select->column_blob(1), select->column_int64(0), session_id, select->column_text(2));
        }
        return std::move(scan.found);
    }
    // Walk the recent chunks newest first, each chunk's lines
    // newest first: the first `result` line decides (an API error, or a normal turn that clears it); the first
    // system/api_retry line after it in that walk belongs to the same turn, and the next older `result` line
    // ends the turn's window.
    std::expected<std::optional<ClaudeApiErrorFacts>, Error> find_last_claude_api_error(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(
            db,
            "SELECT body, created_at FROM ("
            "SELECT event_id, body, created_at FROM agent_transcript_event WHERE session_id = ?1 "
            "ORDER BY event_id DESC LIMIT ?2) "
            "WHERE length(body) <= ?3 AND ({POSITION(body, CAST('\"type\":\"result\"' AS BLOB))} > 0 "
            "OR {POSITION(body, CAST('\"api_retry\"' AS BLOB))} > 0) "
            "ORDER BY event_id DESC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, kHarnessErrorRecentChunks); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(3, kHarnessErrorMaxChunkBytes); !r)
        {
            return std::unexpected(r.error());
        }
        ClaudeApiErrorScan scan;
        while (!scan.done)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            scan.feed(select->column_blob(0), select->column_text(1));
        }
        return std::move(scan.found);
    }

    // The board poll's batched twin of the two reads above,
    // the same two-statement shape as read_transcript_event_tails: per chunk of ids, statement 1 is each
    // session's cutoff (the event_id of its kHarnessErrorRecentChunks-th newest row, NULL = fewer rows), statement 2
    // the rows at or above it that pass the UNION of the two per-row prefilters. event_id is global, so one
    // ORDER BY event_id DESC walks every session newest first; each session's two scans are fed only the chunks
    // their own per-row prefilter admits, and the same ClaudeApiErrorScan / TurnOutcomeScan decide -- so a
    // session's result is the per-row result. A session whose scans are both done has its later rows skipped
    // without copying the body.
    std::expected<std::unordered_map<std::string, ClaudeTurnFacts>, Error> find_claude_turn_facts_for_sessions(
        Database& db, const std::vector<std::string>& session_ids)
    {
        constexpr std::size_t kChunk = 400;
        struct Scans
        {
            ClaudeApiErrorScan api_error;
            TurnOutcomeScan outcome;
        };
        std::unordered_map<std::string, Scans> scans;
        std::vector<std::string> unique_ids;
        unique_ids.reserve(session_ids.size());
        for (const auto& id : session_ids)
        {
            if (scans.try_emplace(id).second)
            {
                unique_ids.push_back(id);
            }
        }
        for (std::size_t first = 0; first < unique_ids.size(); first += kChunk)
        {
            const std::size_t last = std::min(unique_ids.size(), first + kChunk);

            std::string cutoff_sql = "WITH w(sid) AS (VALUES ";
            for (std::size_t i = first; i < last; ++i)
            {
                cutoff_sql += i == first ? "(?)" : ",(?)";
            }
            cutoff_sql += ") SELECT sid, (SELECT e.event_id FROM agent_transcript_event e WHERE e.session_id = w.sid "
                          "ORDER BY e.event_id DESC LIMIT 1 OFFSET ?) FROM w";
            auto cutoffs = Statement::create(db, cutoff_sql);
            if (!cutoffs)
            {
                return std::unexpected(cutoffs.error());
            }
            int param = 1;
            for (std::size_t i = first; i < last; ++i)
            {
                if (auto r = cutoffs->bind(param++, std::string_view(unique_ids[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = cutoffs->bind(param, kHarnessErrorRecentChunks - 1); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::pair<std::string, std::int64_t>> lows;
            while (true)
            {
                auto row = cutoffs->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                lows.emplace_back(cutoffs->column_text(0), cutoffs->column_is_null(1) ? 0 : cutoffs->column_int64(1));
            }
            if (lows.empty())
            {
                continue;
            }

            std::string rows_sql = "WITH w(sid, lo) AS (VALUES ";
            for (std::size_t i = 0; i < lows.size(); ++i)
            {
                rows_sql += i == 0 ? "(?,?)" : ",(?,?)";
            }
            rows_sql += ") SELECT e.session_id, e.event_id, e.body, e.created_at FROM w "
                        "JOIN agent_transcript_event e ON e.session_id = w.sid AND e.event_id >= w.lo "
                        "WHERE length(e.body) <= ? AND ({POSITION(e.body, CAST('\"type\":\"result\"' AS BLOB))} > 0 "
                        "OR {POSITION(e.body, CAST('\"api_retry\"' AS BLOB))} > 0 "
                        "OR {POSITION(e.body, CAST('\"kaarne_event\"' AS BLOB))} > 0) "
                        "ORDER BY e.event_id DESC";
            auto select = Statement::create(db, rows_sql);
            if (!select)
            {
                return std::unexpected(select.error());
            }
            param = 1;
            for (const auto& [sid, lo] : lows)
            {
                if (auto r = select->bind(param++, std::string_view(sid)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = select->bind(param++, lo); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = select->bind(param, kHarnessErrorMaxChunkBytes); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string sid = select->column_text(0);
                const auto found = scans.find(sid);
                if (found == scans.end() || (found->second.api_error.done && found->second.outcome.done))
                {
                    continue;
                }
                auto& scan = found->second;
                const std::string chunk = select->column_blob(2);
                const std::string created_at = select->column_text(3);
                const bool has_result = chunk.find("\"type\":\"result\"") != std::string::npos;
                // find_last_claude_api_error's prefilter: result OR api_retry.
                if (!scan.api_error.done && (has_result || chunk.find("\"api_retry\"") != std::string::npos))
                {
                    scan.api_error.feed(chunk, created_at);
                }
                // find_last_codex_turn_outcome's prefilter: result OR kaarne_event.
                if (!scan.outcome.done && (has_result || chunk.find("\"kaarne_event\"") != std::string::npos))
                {
                    scan.outcome.feed(chunk, select->column_int64(1), sid, created_at);
                }
            }
        }
        std::unordered_map<std::string, ClaudeTurnFacts> out;
        out.reserve(scans.size());
        for (auto& [sid, scan] : scans)
        {
            out.emplace(sid, ClaudeTurnFacts{.api_error = std::move(scan.api_error.found), .turn_outcome = std::move(scan.outcome.found),
                                                  .live_retry = std::move(scan.api_error.live_retry)});
        }
        return out;
    }
} // namespace kaarne::Storage
