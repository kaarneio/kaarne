// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentWatchStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<std::string, Error> generate_watch_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] AgentWatchRow row_from_statement(Statement& stmt)
        {
            AgentWatchRow row;
            row.watch_id = stmt.column_text(0);
            row.workspace_id = stmt.column_int64(1);
            row.watcher_session_id = stmt.column_text(2);
            row.target_session_id = stmt.column_text(3);
            row.on_condition = stmt.column_text(4);
            row.status = stmt.column_text(5);
            row.created_at = stmt.column_text(6);
            if (!stmt.column_is_null(7))
            {
                row.fired_at = stmt.column_text(7);
            }
            if (!stmt.column_is_null(8))
            {
                row.author_id = stmt.column_int64(8);
            }
            return row;
        }

        constexpr std::string_view kAgentWatchSelect =
            "SELECT watch_id, workspace_id, watcher_session_id, target_session_id, on_condition, status, created_at, "
            "fired_at, author_id FROM agent_watch ";

        [[nodiscard]] bool is_known_condition(std::string_view on_condition)
        {
            return on_condition == "needs_input" || on_condition == "exited" || on_condition == "question";
        }
    } // namespace

    std::expected<std::string, Error> create_watch(
        Database& db, std::int64_t workspace_id, std::string_view watcher_session_id, std::string_view target_session_id,
        std::string_view on_condition, const AgentWatchProvenance& provenance)
    {
        if (!is_known_condition(on_condition))
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_watch: `on` must be one of needs_input/exited/question, got \"" +
                                                std::string(on_condition) + "\""});
        }
        auto target_exists = row_exists(db, "SELECT 1 FROM agent_session WHERE session_id = ?", target_session_id);
        if (!target_exists)
        {
            return std::unexpected(target_exists.error());
        }
        if (!*target_exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_watch: no session \"" + std::string(target_session_id) + "\" to watch"});
        }

        auto watch_id = generate_watch_id(db);
        if (!watch_id)
        {
            return std::unexpected(watch_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO agent_watch (watch_id, workspace_id, watcher_session_id, target_session_id, on_condition, "
            "status, created_at, fired_at, author_id) VALUES (?, ?, ?, ?, ?, 'active', {NOW}, NULL, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *watch_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, watcher_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, target_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, on_condition); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 6, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *watch_id;
    }

    std::expected<std::vector<AgentWatchRow>, Error> list_active_watches_for_watcher(Database& db, std::string_view watcher_session_id)
    {
        auto stmt = Statement::create(
            db,
            std::string(kAgentWatchSelect) + "WHERE watcher_session_id = ? AND status = 'active' ORDER BY created_at");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, watcher_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<AgentWatchRow> out;
        for (;;)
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
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<void, Error> mark_watch_fired(Database& db, std::string_view watch_id)
    {
        auto stmt = Statement::create(
            db, "UPDATE agent_watch SET status = 'fired', fired_at = {NOW} WHERE watch_id = ? AND status != 'fired'");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, watch_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<AgentWatchRow>, Error> list_recent_fired_watches(Database& db, std::int64_t workspace_id, int limit)
    {
        auto stmt = Statement::create(
            db,
            std::string(kAgentWatchSelect) + "WHERE workspace_id = ? AND status = 'fired' ORDER BY fired_at DESC LIMIT ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<AgentWatchRow> out;
        for (;;)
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
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::vector<AgentWatchRow>, Error> list_recent_fired_watches_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit)
    {
        // A principal with zero memberships is a real, valid caller (not
        // an error) — "IN ()" is invalid SQLite syntax, so this is the one
        // case worth short-circuiting before ever building a statement.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<AgentWatchRow>{};
        }

        std::string sql = std::string(kAgentWatchSelect) + "WHERE status = 'fired'";
        if (workspace_ids)
        {
            sql += " AND workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
        }
        sql += " ORDER BY fired_at DESC LIMIT ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (workspace_ids)
        {
            for (const auto workspace_id : *workspace_ids)
            {
                if (auto r = stmt->bind(index++, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (auto r = stmt->bind(index++, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<AgentWatchRow> out;
        for (;;)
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
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }
} // namespace kaarne::Storage
