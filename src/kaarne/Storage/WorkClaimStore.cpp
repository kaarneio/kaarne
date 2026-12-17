// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/WorkClaimStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        // Same small per-file helpers every other store in this
        // directory duplicates rather than shares (AgentProfileStore.cpp's
        // own identical copy, and its own comment on why).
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

        [[nodiscard]] WorkClaimRow row_from_statement(Statement& stmt)
        {
            WorkClaimRow row;
            row.task_id = stmt.column_text(0);
            row.session_id = stmt.column_text(1);
            row.claimed_at = stmt.column_text(2);
            if (!stmt.column_is_null(3))
            {
                row.expires_at = stmt.column_text(3);
            }
            if (!stmt.column_is_null(4))
            {
                row.author_id = stmt.column_int64(4);
            }
            return row;
        }

        constexpr std::string_view kWorkClaimSelect = "SELECT task_id, session_id, claimed_at, expires_at, author_id FROM work_claim ";
    } // namespace

    std::expected<std::optional<std::string>, Error> active_task_claim_holder(Database& db, std::string_view task_id)
    {
        // Whoever currently holds an ACTIVE claim (expires_at NULL, or
        // still in the future) — a row that's merely expired doesn't
        // count as a holder here, same "silently reclaimed" reading
        // claim_task's own header comment describes.
        auto stmt =
            Statement::create(db, "SELECT session_id FROM work_claim WHERE task_id = ?1 AND (expires_at IS NULL OR expires_at > {NOW})");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<void, Error> claim_task(
        Database& db, std::string_view task_id, std::string_view session_id, std::optional<int> ttl_seconds,
        const WorkClaimProvenance& provenance)
    {
        auto task_exists = row_exists(db, "SELECT 1 FROM task WHERE task_id = ?", task_id);
        if (!task_exists)
        {
            return std::unexpected(task_exists.error());
        }
        if (!*task_exists)
        {
            return std::unexpected(Error{.code = 0, .message = "claim_task: no task \"" + std::string(task_id) + "\""});
        }

        auto holder = active_task_claim_holder(db, task_id);
        if (!holder)
        {
            return std::unexpected(holder.error());
        }
        if (holder->has_value() && **holder != session_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "claim_task: task \"" + std::string(task_id) + "\" is already claimed by another session"});
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO work_claim (task_id, session_id, claimed_at, expires_at, author_id) "
            "VALUES (?1, ?2, {NOW}, CASE WHEN ?3 IS NULL THEN NULL ELSE datetime('now', '+' || ?3 || ' seconds') END, ?4) "
            "ON CONFLICT(task_id) DO UPDATE SET session_id = excluded.session_id, claimed_at = excluded.claimed_at, "
            "expires_at = excluded.expires_at, author_id = excluded.author_id");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (ttl_seconds)
        {
            if (auto r = upsert->bind(3, static_cast<std::int64_t>(*ttl_seconds)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else
        {
            if (auto r = upsert->bind_null(3); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = bind_int_or_null(*upsert, 4, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> release_task_claim(Database& db, std::string_view task_id, std::string_view session_id)
    {
        auto exists = Statement::create(db, "SELECT 1 FROM work_claim WHERE task_id = ? AND session_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exists->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto exists_row = exists->step();
        if (!exists_row)
        {
            return std::unexpected(exists_row.error());
        }
        if (!*exists_row)
        {
            return false;
        }

        auto del = Statement::create(db, "DELETE FROM work_claim WHERE task_id = ? AND session_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<WorkClaimRow>, Error> get_task_claim(Database& db, std::string_view task_id)
    {
        auto stmt = Statement::create(db, std::string(kWorkClaimSelect) + "WHERE task_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, task_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<WorkClaimRow>{};
        }
        return std::optional<WorkClaimRow>{row_from_statement(*stmt)};
    }

    std::expected<std::vector<WorkClaimRow>, Error> list_session_claims(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, std::string(kWorkClaimSelect) + "WHERE session_id = ? ORDER BY claimed_at");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<WorkClaimRow> out;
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
