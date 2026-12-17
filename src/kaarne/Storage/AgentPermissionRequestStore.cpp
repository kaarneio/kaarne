// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentPermissionRequestStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<std::string, Error> generate_request_id(Database& db)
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

        [[nodiscard]] std::optional<std::string> optional_column_text(const Statement& stmt, int index)
        {
            if (stmt.column_is_null(index))
            {
                return std::nullopt;
            }
            return stmt.column_text(index);
        }

        [[nodiscard]] AgentPermissionRequestRow row_from_statement(const Statement& stmt)
        {
            return AgentPermissionRequestRow{
                .request_id = stmt.column_text(0),
                .session_id = stmt.column_text(1),
                .tool_name = stmt.column_text(2),
                .tool_input = stmt.column_text(3),
                .tool_use_id = stmt.column_text(4),
                .status = stmt.column_text(5),
                .message = optional_column_text(stmt, 6),
                .created_at = stmt.column_text(7),
                .decided_at = optional_column_text(stmt, 8),
                .updated_input = optional_column_text(stmt, 9),
            };
        }

        constexpr std::string_view kSelectColumns =
            "request_id, session_id, tool_name, tool_input, tool_use_id, status, message, created_at, decided_at, updated_input";
    } // namespace

    std::expected<std::string, Error> create_permission_request(
        Database& db, std::string_view session_id, std::string_view tool_name, std::string_view tool_input,
        std::string_view tool_use_id)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_request: session_id must not be empty"});
        }
        if (tool_name.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_request: tool_name must not be empty"});
        }
        if (tool_use_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_permission_request: tool_use_id must not be empty"});
        }

        auto request_id = generate_request_id(db);
        if (!request_id)
        {
            return std::unexpected(request_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO agent_permission_request "
            "(request_id, session_id, tool_name, tool_input, tool_use_id, status, created_at) "
            "VALUES (?, ?, ?, ?, ?, 'pending', {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *request_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, tool_name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, tool_input); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, tool_use_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *request_id;
    }

    std::expected<std::optional<AgentPermissionRequestRow>, Error> get_permission_request(
        Database& db, std::string_view request_id)
    {
        auto select = Statement::create(
            db, "SELECT " + std::string(kSelectColumns) + " FROM agent_permission_request WHERE request_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, request_id); !r)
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
            return std::nullopt;
        }
        return row_from_statement(*select);
    }

    std::expected<std::vector<AgentPermissionRequestRow>, Error> list_permission_requests(
        Database& db, std::string_view session_id, std::optional<std::string_view> status_filter)
    {
        std::string sql = "SELECT " + std::string(kSelectColumns) + " FROM agent_permission_request WHERE session_id = ?";
        if (status_filter)
        {
            sql += " AND status = ?";
        }
        sql += " ORDER BY created_at DESC, {SEQ} DESC";

        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (status_filter)
        {
            if (auto r = select->bind(2, *status_filter); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<AgentPermissionRequestRow> out;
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

    std::expected<bool, Error> decide_permission_request(
        Database& db, std::string_view request_id, std::string_view status, std::optional<std::string_view> message,
        std::optional<std::string_view> updated_input)
    {
        if (status != "allow" && status != "deny")
        {
            return std::unexpected(Error{.code = 0, .message = "decide_permission_request: status must be \"allow\" or \"deny\""});
        }
        if (updated_input && status != "allow")
        {
            return std::unexpected(Error{.code = 0, .message = "decide_permission_request: updated_input is only valid with \"allow\""});
        }
        if (updated_input && updated_input->size() > kMaxPermissionUpdatedInputBytes)
        {
            return std::unexpected(Error{.code = 0, .message = "decide_permission_request: updated_input exceeds kMaxPermissionUpdatedInputBytes"});
        }

        auto update = Statement::create(
            db,
            "UPDATE agent_permission_request SET status = ?, message = ?, updated_input = ?, decided_at = {NOW} "
            "WHERE request_id = ? AND status = 'pending'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, status); !r)
        {
            return std::unexpected(r.error());
        }
        if (message)
        {
            if (auto r = update->bind(2, *message); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = update->bind_null(2); !r)
        {
            return std::unexpected(r.error());
        }
        if (updated_input)
        {
            if (auto r = update->bind(3, *updated_input); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = update->bind_null(3); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, request_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // sqlite3_changes tells us whether the conditional UPDATE actually
        // matched a still-pending row — same "0 rows = false, not a
        // silent no-op success" discipline as WorkspaceStore's own
        // assign_repo. This is what makes decide_permission_request safe
        // against a double-decide race: the SECOND call's WHERE clause
        // (status = 'pending') no longer matches once the first succeeded.
        // The connection's own counter instead of the SQLite-only
        // `SELECT changes()` -- the same number.
        return db.changes() > 0;
    }
} // namespace kaarne::Storage
