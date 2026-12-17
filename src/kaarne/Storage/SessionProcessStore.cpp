// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SessionProcessStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <iterator>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kSessionProcessSelect =
            "SELECT session_id, pid, start_time, parent_pid, image, command_line, first_seen_at FROM session_process ";

        [[nodiscard]] SessionProcessRow row_from_statement(const Statement& stmt)
        {
            SessionProcessRow row;
            row.session_id = stmt.column_text(0);
            row.pid = stmt.column_int64(1);
            row.start_time = stmt.column_int64(2);
            row.parent_pid = stmt.column_is_null(3) ? 0 : stmt.column_int64(3);
            row.image = stmt.column_is_null(4) ? std::string() : stmt.column_text(4);
            row.command_line = stmt.column_is_null(5) ? std::string() : stmt.column_text(5);
            row.first_seen_at = stmt.column_is_null(6) ? std::string() : stmt.column_text(6);
            return row;
        }

        [[nodiscard]] std::expected<std::vector<SessionProcessRow>, Error> collect(Statement& stmt)
        {
            std::vector<SessionProcessRow> out;
            for (;;)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out.push_back(row_from_statement(stmt));
            }
            return out;
        }
    } // namespace

    std::expected<int, Error> record_session_processes(
        Database& db, std::string_view session_id, const std::vector<SessionProcessRow>& rows)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "record_session_processes: empty session_id"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        int inserted = 0;
        for (const auto& row : rows)
        {
            if (row.pid <= 0 || row.start_time == 0)
            {
                continue;
            }
            auto insert = Statement::create(
                db,
                "INSERT INTO session_process "
                "(session_id, pid, start_time, parent_pid, image, command_line, first_seen_at) "
                "VALUES (?, ?, ?, ?, ?, ?, {NOW}) ON CONFLICT DO NOTHING RETURNING pid");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, row.pid); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(3, row.start_time); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = row.parent_pid > 0 ? insert->bind(4, row.parent_pid) : insert->bind_null(4); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = row.image.empty() ? insert->bind_null(5) : insert->bind(5, std::string_view(row.image)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = row.command_line.empty() ? insert->bind_null(6) : insert->bind(6, std::string_view(row.command_line));
                !r)
            {
                return std::unexpected(r.error());
            }
            // RETURNING yields a row only when the insert actually happened
            // (an ignored duplicate returns nothing) -- the whole DML runs on
            // this first step, same as Mailbox.cpp's own RETURNING claim.
            auto stepped = insert->step();
            if (!stepped)
            {
                return std::unexpected(stepped.error());
            }
            inserted += *stepped ? 1 : 0;
        }
        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return inserted;
    }

    std::expected<std::vector<SessionProcessRow>, Error> list_session_processes(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db, std::string(kSessionProcessSelect) + "WHERE session_id = ? ORDER BY first_seen_at, start_time, pid");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<std::vector<SessionProcessRow>, Error> find_session_processes_by_identity(
        Database& db, const std::vector<ProcessIdentityKey>& identities)
    {
        std::vector<SessionProcessRow> out;
        for (const auto& identity : identities)
        {
            if (identity.pid <= 0 || identity.start_time == 0)
            {
                continue;
            }
            auto one = Statement::create(db, std::string(kSessionProcessSelect) + "WHERE pid = ? AND start_time = ?");
            if (!one)
            {
                return std::unexpected(one.error());
            }
            if (auto r = one->bind(1, identity.pid); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = one->bind(2, identity.start_time); !r)
            {
                return std::unexpected(r.error());
            }
            auto rows = collect(*one);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            out.insert(out.end(), std::make_move_iterator(rows->begin()), std::make_move_iterator(rows->end()));
        }
        return out;
    }
} // namespace kaarne::Storage
