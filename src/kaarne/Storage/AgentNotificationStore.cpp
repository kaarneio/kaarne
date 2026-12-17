// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentNotificationStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <string>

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

        [[nodiscard]] std::expected<std::string, Error> generate_notification_id(Database& db)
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

        [[nodiscard]] AgentNotificationRow row_from_statement(Statement& stmt)
        {
            AgentNotificationRow row;
            row.notification_id = stmt.column_text(0);
            row.workspace_id = stmt.column_int64(1);
            row.session_id = stmt.column_text(2);
            row.message = stmt.column_text(3);
            row.status = stmt.column_text(4);
            row.created_at = stmt.column_text(5);
            if (!stmt.column_is_null(6))
            {
                row.dismissed_at = stmt.column_text(6);
            }
            if (!stmt.column_is_null(7))
            {
                row.author_id = stmt.column_int64(7);
            }
            // v74 — column 8, appended after author_id; see this function's
            // own callers below, every SELECT list in this file now carries
            // it in that same position.
            row.kind = stmt.column_text(8);
            return row;
        }

        // Columns qualified with the table prefix: the one caller of this
        // (list_active_notifications_for_workspace, below) JOINs against
        // agent_session, which ALSO has its own workspace_id and status
        // columns — an unqualified SELECT list is ambiguous the moment
        // that join is in play (SQLite refuses the whole query with
        // "ambiguous column name" rather than silently guessing).
        constexpr std::string_view kAgentNotificationSelect =
            "SELECT agent_notification.notification_id, agent_notification.workspace_id, agent_notification.session_id, "
            "agent_notification.message, agent_notification.status, agent_notification.created_at, "
            "agent_notification.dismissed_at, agent_notification.author_id, agent_notification.kind "
            "FROM agent_notification ";
    } // namespace

    std::expected<bool, Error> create_notification_once(
        Database& db, std::int64_t workspace_id, std::string_view session_id, std::string_view once_key, std::string_view message,
        std::string_view kind)
    {
        if (message.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_notification_once: `message` is required and cannot be empty"});
        }
        auto session_exists = row_exists(db, "SELECT 1 FROM agent_session WHERE session_id = ?", session_id);
        if (!session_exists)
        {
            return std::unexpected(session_exists.error());
        }
        if (!*session_exists)
        {
            return std::unexpected(Error{.code = 0, .message = "create_notification_once: no session \"" + std::string(session_id) + "\""});
        }
        const std::string notification_id = sha256_hex(std::string(kind) + "|" + std::string(once_key)).substr(0, 32);
        auto insert = Statement::create(
            db,
            "INSERT INTO agent_notification (notification_id, workspace_id, session_id, message, status, created_at, kind) "
            "VALUES (?1, ?2, ?3, ?4, 'active', {NOW}, ?5) ON CONFLICT(notification_id) DO NOTHING");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, std::string_view(notification_id)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, message); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::string, Error> create_notification(
        Database& db, std::int64_t workspace_id, std::string_view session_id, std::string_view message,
        const AgentNotificationProvenance& provenance, std::string_view kind)
    {
        if (message.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_notification: `message` is required and cannot be empty"});
        }
        auto session_exists = row_exists(db, "SELECT 1 FROM agent_session WHERE session_id = ?", session_id);
        if (!session_exists)
        {
            return std::unexpected(session_exists.error());
        }
        if (!*session_exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_notification: no session \"" + std::string(session_id) + "\""});
        }

        auto notification_id = generate_notification_id(db);
        if (!notification_id)
        {
            return std::unexpected(notification_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO agent_notification (notification_id, workspace_id, session_id, message, status, created_at, "
            "dismissed_at, author_id, kind) VALUES (?, ?, ?, ?, 'active', {NOW}, NULL, ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *notification_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, message); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 5, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *notification_id;
    }

    std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_workspace(
        Database& db, std::int64_t workspace_id, int limit)
    {
        auto stmt = Statement::create(
            db,
            std::string(kAgentNotificationSelect) +
                "JOIN agent_session ON agent_session.session_id = agent_notification.session_id "
                "WHERE agent_notification.workspace_id = ? AND agent_notification.status = 'active' "
                "AND agent_session.status IN ('running', 'sleeping') "
                "ORDER BY agent_notification.created_at DESC, agent_notification.{SEQ} DESC LIMIT ?");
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
        std::vector<AgentNotificationRow> out;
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

    std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit)
    {
        // A principal with zero memberships is a real, valid caller (not
        // an error) — "IN ()" is invalid SQLite syntax, so this is the one
        // case worth short-circuiting before ever building a statement.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<AgentNotificationRow>{};
        }

        std::string sql = std::string(kAgentNotificationSelect) +
            "JOIN agent_session ON agent_session.session_id = agent_notification.session_id "
            "WHERE agent_notification.status = 'active' AND agent_session.status IN ('running', 'sleeping')";
        if (workspace_ids)
        {
            sql += " AND agent_notification.workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
        }
        sql += " ORDER BY agent_notification.created_at DESC, agent_notification.{SEQ} DESC LIMIT ?";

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
        std::vector<AgentNotificationRow> out;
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

    std::expected<std::vector<AgentNotificationRow>, Error> list_active_notifications_for_sessions(
        Database& db, const std::vector<std::string>& session_ids, std::string_view kind)
    {
        // Same empty-set short-circuit as list_active_notifications_for_
        // workspaces above — "IN ()" is invalid SQLite syntax, and a
        // caller building JSON for zero rows is a real, harmless case
        // (agent_session_rows_json's own empty-rows early paths).
        if (session_ids.empty())
        {
            return std::vector<AgentNotificationRow>{};
        }

        std::string placeholders;
        placeholders.reserve(session_ids.size() * 2);
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }

        // Deliberately NOT JOINed against agent_session (unlike
        // list_active_notifications_for_workspace(s) above) — see this
        // function's own header comment (AgentNotificationStore.hpp) for
        // why: the caller already knows which rows it's building JSON for.
        // Newest-created first, same convention every other list_* in this
        // file follows, so a caller that only wants ONE per session can
        // just keep the first match per session_id.
        std::string sql = std::string(kAgentNotificationSelect) +
            "WHERE agent_notification.status = 'active' AND agent_notification.kind = ? "
            "AND agent_notification.session_id IN (" +
            placeholders + ") ORDER BY agent_notification.created_at DESC, agent_notification.{SEQ} DESC";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, kind); !r)
        {
            return std::unexpected(r.error());
        }
        int index = 2;
        for (const auto& session_id : session_ids)
        {
            if (auto r = stmt->bind(index++, session_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<AgentNotificationRow> out;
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

    std::expected<bool, Error> dismiss_notification(Database& db, std::string_view notification_id, std::int64_t workspace_id)
    {
        // row_exists (above) only binds one placeholder; this needs two
        // (notification_id AND workspace_id, so a guessed id from another
        // workspace can't be dismissed), so it's a plain inline check
        // instead of that shared helper.
        auto stmt = Statement::create(db, "SELECT 1 FROM agent_notification WHERE notification_id = ? AND workspace_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, notification_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = stmt->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return false;
        }

        auto update = Statement::create(
            db,
            "UPDATE agent_notification SET status = 'dismissed', dismissed_at = {NOW} "
            "WHERE notification_id = ? AND workspace_id = ? AND status != 'dismissed'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, notification_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }
} // namespace kaarne::Storage
