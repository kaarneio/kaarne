// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ToolCallStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>

namespace kaarne::Storage
{
    namespace
    {
        // Same small per-file helper every other store in this directory
        // duplicates rather than shares — SessionReportStore.cpp's own
        // identical copy, and its own comment on why. Distinct from THAT
        // file's bind_text_or_null: this one is optional-based (nullopt =
        // NULL), not empty-string-based, because tool_call_complete's own
        // result_json/error must let a caller store a genuinely empty
        // string as a real value distinct from "not provided".
        [[nodiscard]] std::expected<void, Error> bind_optional_text(Statement& stmt, int index, std::optional<std::string_view> value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] ToolCallRow row_from_statement(Statement& stmt)
        {
            ToolCallRow row;
            row.id = stmt.column_int64(0);
            row.session_id = stmt.column_text(1);
            row.name = stmt.column_text(2);
            if (!stmt.column_is_null(3))
            {
                row.parameters_json = stmt.column_text(3);
            }
            if (!stmt.column_is_null(4))
            {
                row.result_json = stmt.column_text(4);
            }
            if (!stmt.column_is_null(5))
            {
                row.error = stmt.column_text(5);
            }
            row.started_at = stmt.column_text(6);
            if (!stmt.column_is_null(7))
            {
                row.completed_at = stmt.column_text(7);
            }
            if (!stmt.column_is_null(8))
            {
                row.duration_ms = stmt.column_int64(8);
            }
            if (!stmt.column_is_null(9))
            {
                row.tool_use_id = stmt.column_text(9);
            }
            return row;
        }

        constexpr std::string_view kToolCallSelect =
            "SELECT id, session_id, name, parameters, result, error, started_at, completed_at, duration_ms, tool_use_id FROM tool_call ";
    } // namespace

    std::expected<std::int64_t, Error> tool_call_start(
        Database& db, std::string_view session_id, std::string_view name, std::string_view parameters_json,
        std::string_view tool_use_id)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "tool_call_start: session_id must not be empty"});
        }
        if (name.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "tool_call_start: name must not be empty"});
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO tool_call (session_id, name, parameters, started_at, tool_use_id) VALUES (?, ?, ?, {NOW}, ?) RETURNING id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 3, parameters_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, tool_use_id); !r)
        {
            return std::unexpected(r.error());
        }
        // RETURNING id (id is the INTEGER PRIMARY KEY rowid alias,
        // so this is the value the follow-up SELECT last_insert_rowid() read)
        // instead of the SQLite-only function. Stepped to DONE so the
        // statement completes -- and an autocommit write commits -- here,
        // with any error surfacing through step(), not in the destructor.
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "tool_call_start: INSERT returned no id"});
        }
        const std::int64_t id = insert->column_int64(0);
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
        return id;
    }

    std::expected<bool, Error> tool_call_complete(
        Database& db, std::int64_t id, std::optional<std::string_view> result_json, std::optional<std::string_view> error)
    {
        if (result_json.has_value() == error.has_value())
        {
            // Both set, or neither set — the consistency rule
            // ("exactly one of result/error should be non-NULL") is a
            // caller-bug refusal here, not something silently coerced one
            // way or the other.
            return std::unexpected(
                Error{.code = 0, .message = "tool_call_complete: exactly one of result_json/error must be set"});
        }

        // duration_ms is computed HERE, from SQLite's own julianday
        // arithmetic against the row's already-stored started_at — never
        // trusted from the caller. Same idiom AgentSessionToolCall.cpp:200
        // already uses for inToolForSec (CAST(... AS INTEGER) truncation,
        // no ROUND — matching that precedent exactly rather than
        // inventing a second rounding convention for the same
        // millisecond-from-julianday shape). WHERE ... AND completed_at
        // IS NULL is the guard that makes this safe against a double-
        // complete race, same as AgentPermissionRequestStore::
        // decide_permission_request's own "status = 'pending'" guard.
        auto update = Statement::create(
            db,
            "UPDATE tool_call SET result = ?, error = ?, completed_at = {NOW}, "
            "duration_ms = CAST((julianday({NOW}) - julianday(started_at)) * 86400000.0 AS INTEGER) "
            "WHERE id = ? AND completed_at IS NULL");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = bind_optional_text(*update, 1, result_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_optional_text(*update, 2, error); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // sqlite3_changes tells us whether the conditional UPDATE actually
        // matched an in-flight row — same "0 rows = false, not a silent
        // no-op success" discipline decide_permission_request's own
        // changes() check uses (the connection's counter, not the
        // SQLite-only `SELECT changes()` -- the same number).
        return db.changes() > 0;
    }

    std::expected<std::int64_t, Error> tool_call_close_open_for_session(
        Database& db, std::string_view session_id, std::string_view reason)
    {
        if (session_id.empty() || reason.empty())
        {
            return std::unexpected(
                Error{.code = 0, .message = "tool_call_close_open_for_session: session_id and reason must not be empty"});
        }
        auto update = Statement::create(
            db,
            "UPDATE tool_call SET error = ?, completed_at = {NOW}, "
            "duration_ms = CAST((julianday({NOW}) - julianday(started_at)) * 86400000.0 AS INTEGER) "
            "WHERE session_id = ? AND completed_at IS NULL");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, reason); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return static_cast<std::int64_t>(db.changes());
    }

    std::expected<ToolCallInFlightResult, Error> tool_call_in_flight(Database& db, std::string_view session_id)
    {
        // Rung one: the (session_id, started_at desc) index answers this
        // directly — the newest still-open row, if any.
        auto select = Statement::create(
            db,
            std::string(kToolCallSelect) + "WHERE session_id = ? AND completed_at IS NULL ORDER BY started_at DESC, id DESC LIMIT 1");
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
        if (*row)
        {
            return ToolCallInFlightResult{.state = ToolCallSessionState::in_flight, .row = row_from_statement(*select)};
        }

        // Rung two: no in-flight row — but does this session have ANY
        // tool_call history at all? A3's own fallback decision (add_
        // tool_call_fields keeping today's transcript scan for sessions
        // that predate this migration) needs exactly this distinction,
        // not just "nothing in flight right now".
        auto exists = Statement::create(db, "SELECT 1 FROM tool_call WHERE session_id = ? LIMIT 1");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto exists_row = exists->step();
        if (!exists_row)
        {
            return std::unexpected(exists_row.error());
        }
        return ToolCallInFlightResult{
            .state = *exists_row ? ToolCallSessionState::idle : ToolCallSessionState::no_rows, .row = std::nullopt};
    }

    std::expected<std::vector<ToolCallRow>, Error> tool_call_timeline(Database& db, std::string_view session_id, std::int64_t limit)
    {
        if (limit <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "tool_call_timeline: limit must be positive"});
        }

        auto select = Statement::create(
            db, std::string(kToolCallSelect) + "WHERE session_id = ? ORDER BY started_at DESC, id DESC LIMIT ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, limit); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<ToolCallRow> out;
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
            out.push_back(row_from_statement(*select));
        }
        return out;
    }

    std::expected<std::vector<ToolCallListRow>, Error> tool_call_list(Database& db, const ToolCallListFilter& filter)
    {
        if (filter.limit <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "tool_call_list: limit must be positive"});
        }
        if (filter.names.empty() || (filter.workspace_ids && filter.workspace_ids->empty()))
        {
            return std::vector<ToolCallListRow>{};
        }

        // `result` is selected as a literal NULL so row_from_statement's
        // fixed column layout is reused without ever loading a result blob.
        std::string sql =
            "SELECT tc.id, tc.session_id, tc.name, tc.parameters, NULL, tc.error, tc.started_at, tc.completed_at, "
            "tc.duration_ms, tc.tool_use_id, s.title, s.role, w.slug "
            "FROM tool_call tc JOIN agent_session s ON s.session_id = tc.session_id "
            "JOIN workspace w ON w.workspace_id = s.workspace_id WHERE tc.name IN (";
        for (std::size_t i = 0; i < filter.names.size(); ++i)
        {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ")";
        if (filter.workspace_ids)
        {
            sql += " AND s.workspace_id IN (";
            for (std::size_t i = 0; i < filter.workspace_ids->size(); ++i)
            {
                sql += i == 0 ? "?" : ",?";
            }
            sql += ")";
        }
        if (!filter.since.empty())
        {
            sql += " AND tc.started_at >= datetime(?)";
        }
        sql += " ORDER BY tc.started_at DESC, tc.id DESC LIMIT ?";

        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        int index = 1;
        for (const auto& name : filter.names)
        {
            if (auto r = select->bind(index++, std::string_view{name}); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (filter.workspace_ids)
        {
            for (const auto id : *filter.workspace_ids)
            {
                if (auto r = select->bind(index++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (!filter.since.empty())
        {
            if (auto r = select->bind(index++, std::string_view{filter.since}); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = select->bind(index, filter.limit); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<ToolCallListRow> out;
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
            ToolCallListRow item;
            item.call = row_from_statement(*select);
            if (!select->column_is_null(10))
            {
                item.session_title = select->column_text(10);
            }
            if (!select->column_is_null(11))
            {
                item.session_role = select->column_text(11);
            }
            item.workspace_slug = select->column_text(12);
            out.push_back(std::move(item));
        }
        return out;
    }

    std::expected<std::vector<ToolCallStat>, Error> tool_call_stats(Database& db)
    {
        // completed_at IS NOT NULL: only finished calls have a
        // duration_ms to average, same reasoning ToolCallStat's own
        // header comment gives. `error` is TEXT, non-empty on failure —
        // SUM(CASE WHEN error IS NOT NULL THEN 1 ELSE 0 END) counts failures
        // in one pass, no second query (CASE, not a bare boolean: Postgres
        // has no sum(boolean)). tool_call_name_idx (name) lets SQLite visit rows
        // already grouped by name instead of sorting a fresh temp b-tree
        // for GROUP BY — EXPLAIN QUERY PLAN shows it for this
        // exact statement; at realistic row counts a full-table pass costs single-
        // digit milliseconds regardless (tool_call_stats_test.cpp's own
        // 5,000-row scale test records the exact number), so a second,
        // purpose-built covering index was judged not worth the extra
        // DDL/migration for this v1 — plain "(name)" already avoids the
        // sort step, which was the only real risk.
        auto select = Statement::create(
            db,
            "SELECT name, COUNT(*), SUM(CASE WHEN error IS NOT NULL THEN 1 ELSE 0 END), AVG(duration_ms) "
            "FROM tool_call WHERE completed_at IS NOT NULL "
            "GROUP BY name ORDER BY COUNT(*) DESC, name ASC");
        if (!select)
        {
            return std::unexpected(select.error());
        }

        std::vector<ToolCallStat> out;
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
            ToolCallStat stat;
            stat.name = select->column_text(0);
            stat.total = select->column_int64(1);
            stat.failed = select->column_int64(2);
            stat.avg_duration_ms = select->column_is_null(3) ? 0.0 : select->column_double(3);
            out.push_back(std::move(stat));
        }
        return out;
    }

    std::expected<std::int64_t, Error> seconds_since_timestamp(Database& db, std::string_view timestamp)
    {
        auto stmt = Statement::create(db, "SELECT CAST((julianday('now') - julianday(?)) * 86400.0 AS INTEGER)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, timestamp); !bound)
        {
            return std::unexpected(bound.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return stmt->column_int64(0);
    }

    namespace
    {
        [[nodiscard]] std::string in_placeholders(std::size_t count)
        {
            std::string out;
            out.reserve(count * 2);
            for (std::size_t i = 0; i < count; ++i)
            {
                out += i == 0 ? "?" : ",?";
            }
            return out;
        }
    } // namespace

    std::expected<std::unordered_map<std::string, ToolCallLastCalls>, Error> tool_call_last_calls_for_sessions(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, ToolCallLastCalls> out;
        for (const auto& id : session_ids)
        {
            out.try_emplace(id);
        }
        // Column 4 (`result`) is a literal NULL, as tool_call_list does: the callers never read it.
        // Column 10 is the elapsed seconds of the open query (the seconds_since_timestamp expression).
        constexpr std::string_view kColumns =
            "SELECT t.id, t.session_id, t.name, t.parameters, NULL, t.error, t.started_at, t.completed_at, t.duration_ms, t.tool_use_id";
        for (std::size_t first = 0; first < session_ids.size(); first += kSessionIdChunk)
        {
            const std::size_t last = std::min(session_ids.size(), first + kSessionIdChunk);
            const std::string in_list = in_placeholders(last - first);
            for (const bool open_pass : {true, false})
            {
                std::string sql(kColumns);
                sql += open_pass ? ", CAST({EPOCH('now')} AS INTEGER) - CAST({EPOCH(t.started_at)} AS INTEGER) " : ", 0 ";
                sql += "FROM tool_call t WHERE t.session_id IN (" + in_list +
                    ") AND t.id = (SELECT t2.id FROM tool_call t2 WHERE t2.session_id = t.session_id";
                sql += open_pass ? " AND t2.completed_at IS NULL" : "";
                sql += " ORDER BY t2.started_at DESC, t2.id DESC LIMIT 1)";
                auto select = Statement::create(db, sql);
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                for (std::size_t i = first; i < last; ++i)
                {
                    if (auto r = select->bind(static_cast<int>(i - first + 1), std::string_view(session_ids[i])); !r)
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
                    ToolCallRow call = row_from_statement(*select);
                    auto& slot = out[call.session_id];
                    if (open_pass)
                    {
                        slot.open_elapsed_sec = select->column_int64(10);
                        slot.open = std::move(call);
                    }
                    else
                    {
                        slot.newest = std::move(call);
                    }
                }
            }
        }
        return out;
    }

    std::expected<std::vector<std::int64_t>, Error> seconds_since_timestamps(Database& db, const std::vector<std::string>& timestamps)
    {
        std::vector<std::int64_t> out(timestamps.size(), 0);
        for (std::size_t first = 0; first < timestamps.size(); first += kSessionIdChunk)
        {
            const std::size_t last = std::min(timestamps.size(), first + kSessionIdChunk);
            std::string sql = "WITH w(i, ts) AS (VALUES ";
            for (std::size_t i = first; i < last; ++i)
            {
                sql += i == first ? "(?,?)" : ",(?,?)";
            }
            sql += ") SELECT i, CAST({EPOCH('now')} AS INTEGER) - CAST({EPOCH(ts)} AS INTEGER) FROM w";
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int param = 1;
            for (std::size_t i = first; i < last; ++i)
            {
                if (auto r = stmt->bind(param++, static_cast<std::int64_t>(i)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(param++, std::string_view(timestamps[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out[static_cast<std::size_t>(stmt->column_int64(0))] = stmt->column_int64(1);
            }
        }
        return out;
    }
} // namespace kaarne::Storage
